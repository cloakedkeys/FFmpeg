/*
 * Copyright (c) 2011 Baptiste Coudurier
 * Copyright (c) 2011 Stefano Sabatini
 * Copyright (c) 2012 Clément Bœsch
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/**
 * @file
 * Libass subtitles burning filter.
 *
 * @see{http://www.matroska.org/technical/specs/subtitles/ssa.html}
 */

#include <math.h>

#include <ass/ass.h>

#include "config.h"
#include "config_components.h"
#if CONFIG_SUBTITLES_FILTER
# include "libavcodec/avcodec.h"
# include "libavcodec/codec_desc.h"
# include "libavformat/avformat.h"
#endif
#include "libavutil/avstring.h"
#include "libavutil/csp.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

#include "colorspace.h"
#include "filters.h"
#include "drawutils.h"
#include "avfilter.h"
#include "formats.h"
#include "video.h"

#define FF_ASS_FEATURE_WRAP_UNICODE     (LIBASS_VERSION >= 0x01600010)

/* Conversion of a color through linear light */
typedef struct ColorMap {
    int enabled;
    av_csp_eotf_function eotf, eotf_inv;
    double src_white, dst_white;    ///< luminance of the largest value, if it isn't fixed
    double matrix[3][3];
} ColorMap;

typedef struct AssContext {
    const AVClass *class;
    ASS_Library  *library;
    ASS_Renderer *renderer;
    ASS_Track    *track;
    char *filename;
    char *script;
    char *fontsdir;
    char *charenc;
    char *force_style;
    int stream_index;
    int alpha;
    uint8_t rgba_map[4];
    int     pix_step[4];       ///< steps per pixel for each plane of the main output
    int original_w, original_h;
    int shaping;
    FFDrawContext draw;
    int wrap_unicode;
    int use_compositor;
    int color_glyphs;
    double reference_white;
    int warned;
#if HAVE_ASS_COMPOSITOR
    ASS_Compositor *compositor;
    int compositing;         ///< whether the compositor is used for the current frame
    FFDrawContext video_draw; ///< like draw, but never with the matrix of the script
    double yuv2rgb[3][3];
    /* Properties of the current frame, which can change at any time */
    int colors_configured;
    enum AVColorPrimaries primaries;
    enum AVColorTransferCharacteristic trc;
    ColorMap script_map;     ///< for the script, except for dialogue in scripts for HDR
    ColorMap sdr_map;        ///< for everything else, which always is sRGB
#endif
} AssContext;

#define OFFSET(x) offsetof(AssContext, x)
#define FLAGS AV_OPT_FLAG_FILTERING_PARAM|AV_OPT_FLAG_VIDEO_PARAM

#define COMMON_OPTIONS \
    {"filename",       "set the filename of file to read",                         OFFSET(filename),   AV_OPT_TYPE_STRING,     {.str = NULL},  0, 0, FLAGS }, \
    {"f",              "set the filename of file to read",                         OFFSET(filename),   AV_OPT_TYPE_STRING,     {.str = NULL},  0, 0, FLAGS }, \
    {"original_size",  "set the size of the original video (used to scale fonts)", OFFSET(original_w), AV_OPT_TYPE_IMAGE_SIZE, {.str = NULL},  0, 0, FLAGS }, \
    {"fontsdir",       "set the directory containing the fonts to read",           OFFSET(fontsdir),   AV_OPT_TYPE_STRING,     {.str = NULL},  0, 0, FLAGS }, \
    {"alpha",          "enable processing of alpha channel",                       OFFSET(alpha),      AV_OPT_TYPE_BOOL,       {.i64 = 0   },         0,        1, FLAGS }, \
    {"compositor",     "let libass blend subtitles before drawing them",          OFFSET(use_compositor), AV_OPT_TYPE_BOOL,   {.i64 = -1  },        -1,        1, FLAGS }, \
    {"color_glyphs",   "use colors of fonts, requires compositor",                OFFSET(color_glyphs), AV_OPT_TYPE_BOOL,     {.i64 = 1   },         0,        1, FLAGS }, \
    {"reference_white", "set the luminance of SDR white for HDR in cd/m^2, 0 uses the one of the script", OFFSET(reference_white), AV_OPT_TYPE_DOUBLE, {.dbl = 0}, 0, 10000, FLAGS }, \

#define SHAPING_OPTIONS \
    {"shaping", "set shaping engine", OFFSET(shaping), AV_OPT_TYPE_INT, { .i64 = -1 }, -1, 1, FLAGS, .unit = "shaping_mode"}, \
        {"auto",    NULL,              0, AV_OPT_TYPE_CONST, {.i64 = -1},                  INT_MIN, INT_MAX, FLAGS, .unit = "shaping_mode"}, \
        {"simple",  "simple shaping",  0, AV_OPT_TYPE_CONST, {.i64 = ASS_SHAPING_SIMPLE},  INT_MIN, INT_MAX, FLAGS, .unit = "shaping_mode"}, \
        {"complex", "complex shaping", 0, AV_OPT_TYPE_CONST, {.i64 = ASS_SHAPING_COMPLEX}, INT_MIN, INT_MAX, FLAGS, .unit = "shaping_mode"}, \

/* libass supports a log level ranging from 0 to 7 */
static const int ass_libavfilter_log_level_map[] = {
    [0] = AV_LOG_FATAL,     /* MSGL_FATAL */
    [1] = AV_LOG_ERROR,     /* MSGL_ERR */
    [2] = AV_LOG_WARNING,   /* MSGL_WARN */
    [3] = AV_LOG_WARNING,   /* <undefined> */
    [4] = AV_LOG_INFO,      /* MSGL_INFO */
    [5] = AV_LOG_INFO,      /* <undefined> */
    [6] = AV_LOG_VERBOSE,   /* MSGL_V */
    [7] = AV_LOG_DEBUG,     /* MSGL_DBG2 */
};

static enum AVColorSpace ass_get_color_space(ASS_YCbCrMatrix ass_matrix, enum AVColorSpace inlink_space) {
    switch (ass_matrix) {
    case YCBCR_NONE:            return inlink_space;
    case YCBCR_SMPTE240M_TV:
    case YCBCR_SMPTE240M_PC:    return AVCOL_SPC_SMPTE240M;
    case YCBCR_FCC_TV:
    case YCBCR_FCC_PC:          return AVCOL_SPC_FCC;
    case YCBCR_BT709_TV:
    case YCBCR_BT709_PC:        return AVCOL_SPC_BT709;
    case YCBCR_BT601_TV:
    case YCBCR_BT601_PC:
    case YCBCR_DEFAULT:
    case YCBCR_UNKNOWN:
    default:                    return AVCOL_SPC_SMPTE170M;
    }
}

static enum AVColorRange ass_get_color_range(ASS_YCbCrMatrix ass_matrix, enum AVColorRange inlink_range) {
    switch (ass_matrix) {
    case YCBCR_NONE:            return inlink_range;
    case YCBCR_SMPTE240M_PC:
    case YCBCR_FCC_PC:
    case YCBCR_BT709_PC:
    case YCBCR_BT601_PC:        return AVCOL_RANGE_JPEG;
    case YCBCR_SMPTE240M_TV:
    case YCBCR_FCC_TV:
    case YCBCR_BT709_TV:
    case YCBCR_BT601_TV:
    case YCBCR_DEFAULT:
    case YCBCR_UNKNOWN:
    default:                    return AVCOL_RANGE_MPEG;
    }
}

static void ass_log(int ass_level, const char *fmt, va_list args, void *ctx)
{
    const int ass_level_clip = av_clip(ass_level, 0,
        FF_ARRAY_ELEMS(ass_libavfilter_log_level_map) - 1);
    const int level = ass_libavfilter_log_level_map[ass_level_clip];

    av_vlog(ctx, level, fmt, args);
    av_log(ctx, level, "\n");
}

#if HAVE_ASS_COMPOSITOR
static int create_compositor(AssContext *ass)
{
    ass->compositor = ass_compositor_new(ass->renderer, ASS_PIXFMT_RGBA16);
    return ass->compositor ? 0 : AVERROR(ENOMEM);
}
#endif

static av_cold int init(AVFilterContext *ctx)
{
    AssContext *ass = ctx->priv;

    /* The range of the option doesn't cover this */
    if (isnan(ass->reference_white)) {
        av_log(ctx, AV_LOG_ERROR, "reference_white has to be a number.\n");
        return AVERROR(EINVAL);
    }

    ass->library = ass_library_init();
    if (!ass->library) {
        av_log(ctx, AV_LOG_ERROR, "Could not initialize libass.\n");
        return AVERROR(EINVAL);
    }
    ass_set_message_cb(ass->library, ass_log, ctx);

    ass_set_fonts_dir(ass->library, ass->fontsdir);
    ass_set_extract_fonts(ass->library, 1);

    ass->renderer = ass_renderer_init(ass->library);
    if (!ass->renderer) {
        av_log(ctx, AV_LOG_ERROR, "Could not initialize libass renderer.\n");
        return AVERROR(EINVAL);
    }

    if (ass->use_compositor > 0) {
#if HAVE_ASS_COMPOSITOR
        int ret = create_compositor(ass);
        if (ret < 0)
            return ret;
#else
        av_log(ctx, AV_LOG_ERROR, "This version of libass has no compositor.\n");
        return AVERROR(ENOSYS);
#endif
    }

    return 0;
}

static av_cold void uninit(AVFilterContext *ctx)
{
    AssContext *ass = ctx->priv;

    if (ass->track)
        ass_free_track(ass->track);
#if HAVE_ASS_COMPOSITOR
    ass_compositor_free(ass->compositor);
#endif
    if (ass->renderer)
        ass_renderer_done(ass->renderer);
    if (ass->library)
        ass_library_done(ass->library);
}

static int query_formats(const AVFilterContext *ctx,
                         AVFilterFormatsConfig **cfg_in,
                         AVFilterFormatsConfig **cfg_out)
{
    return ff_set_common_formats2(ctx, cfg_in, cfg_out,
                                  ff_draw_supported_pixel_formats(0));
}

static int is_hdr(enum AVColorTransferCharacteristic trc)
{
    return trc == AVCOL_TRC_SMPTE2084 || trc == AVCOL_TRC_ARIB_STD_B67;
}

#if HAVE_ASS_COMPOSITOR
static int is_hdr_script(const ASS_Track *track)
{
    return track->TransferFunction == ASS_TRANSFER_PQ ||
           track->TransferFunction == ASS_TRANSFER_HLG;
}

/* Whether the script wasn't made for a certain video. Otherwise, colors of scripts for
 * SDR are supposed to match SDR video, whatever the script declares. */
static int is_generic_script(const ASS_Track *track)
{
    return track->ColorMatch == ASS_COLOR_MATCH_GENERIC;
}

static enum AVColorTransferCharacteristic get_script_trc(const ASS_Track *track)
{
    switch (track->TransferFunction) {
    case ASS_TRANSFER_SDR:
    case ASS_TRANSFER_BT1886:   return AVCOL_TRC_BT709;
    case ASS_TRANSFER_PQ:       return AVCOL_TRC_SMPTE2084;
    case ASS_TRANSFER_HLG:      return AVCOL_TRC_ARIB_STD_B67;
    case ASS_TRANSFER_LINEAR:   return AVCOL_TRC_LINEAR;
    default:                    return AVCOL_TRC_IEC61966_2_1;
    }
}

static enum AVColorPrimaries get_script_primaries(const ASS_Track *track)
{
    switch (track->ColorPrimaries) {
    case ASS_PRIMARIES_BT709:       return AVCOL_PRI_BT709;
    case ASS_PRIMARIES_BT2020:      return AVCOL_PRI_BT2020;
    case ASS_PRIMARIES_DISPLAY_P3:  return AVCOL_PRI_SMPTE432;
    case ASS_PRIMARIES_BT601_525:   return AVCOL_PRI_SMPTE170M;
    case ASS_PRIMARIES_BT601_625:   return AVCOL_PRI_BT470BG;
    default:                        return is_hdr_script(track) ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
    }
}

/* Whether colors were made for VSFilter, which used this matrix without knowing the
 * one of the video. None of the scripts with newer headers were, unless they say so. */
static int has_matrix(const ASS_Track *track)
{
    return track->YCbCrMatrix != YCBCR_NONE && track->YCbCrMatrix != YCBCR_UNKNOWN &&
           (track->YCbCrMatrix != YCBCR_DEFAULT ||
            (!is_hdr_script(track) && !is_generic_script(track)));
}

/* Bradford adaptation, as white is supposed to stay white. This is for matrices from
 * ff_fill_rgb2xyz_table(), where white has x + y + z = 1 instead of Y = 1. */
static void get_white_adaptation(double matrix[3][3], const AVWhitepointCoefficients *src,
                                 const AVWhitepointCoefficients *dst)
{
    static const double bradford[3][3] = {
        {  0.8951,  0.2664, -0.1614 },
        { -0.7502,  1.7135,  0.0367 },
        {  0.0389, -0.0685,  1.0296 },
    };
    const double sx = av_q2d(src->x), sy = av_q2d(src->y);
    const double dx = av_q2d(dst->x), dy = av_q2d(dst->y);
    const double src_xyz[3] = { sx, sy, 1 - sx - sy };
    const double dst_xyz[3] = { dx, dy, 1 - dx - dy };
    double src_cone[3], dst_cone[3], inverse[3][3], scaled[3][3];

    ff_matrix_mul_3x3_vec(src_cone, src_xyz, bradford);
    ff_matrix_mul_3x3_vec(dst_cone, dst_xyz, bradford);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            scaled[i][j] = bradford[i][j] * dst_cone[i] / src_cone[i];
    ff_matrix_invert_3x3(bradford, inverse);
    ff_matrix_mul_3x3(matrix, scaled, inverse);
}

static void set_color_map(ColorMap *map,
                          enum AVColorTransferCharacteristic src_trc,
                          enum AVColorPrimaries src_primaries,
                          enum AVColorTransferCharacteristic dst_trc,
                          enum AVColorPrimaries dst_primaries,
                          double white)
{
    const AVColorPrimariesDesc *src = av_csp_primaries_desc_from_id(src_primaries);
    const AVColorPrimariesDesc *dst = av_csp_primaries_desc_from_id(dst_primaries);
    double rgb2xyz[3][3], xyz2rgb[3][3];

    ff_fill_rgb2xyz_table(&dst->prim, &dst->wp, rgb2xyz);
    ff_matrix_invert_3x3(rgb2xyz, xyz2rgb);
    ff_fill_rgb2xyz_table(&src->prim, &src->wp, rgb2xyz);
    if (av_cmp_q(src->wp.x, dst->wp.x) || av_cmp_q(src->wp.y, dst->wp.y)) {
        double adaptation[3][3], adapted[3][3];
        get_white_adaptation(adaptation, &src->wp, &dst->wp);
        ff_matrix_mul_3x3(adapted, rgb2xyz, adaptation);
        memcpy(rgb2xyz, adapted, sizeof(rgb2xyz));
    }
    ff_matrix_mul_3x3(map->matrix, rgb2xyz, xyz2rgb);

    /* HLG is relative too, but always for a display with 1000 cd/m^2. Then, 75 %
     * are 203 cd/m^2. */
    map->eotf      = av_csp_itu_eotf(src_trc);
    map->eotf_inv  = av_csp_itu_eotf_inv(dst_trc);
    map->src_white = src_trc == AVCOL_TRC_ARIB_STD_B67 ? 1000 : white;
    map->dst_white = dst_trc == AVCOL_TRC_ARIB_STD_B67 ? 1000 : white;
    map->enabled   = src_trc != dst_trc || src_primaries != dst_primaries;
}

static void map_color(const ColorMap *map, double rgb[3])
{
    double linear[3];

    if (!map->enabled)
        return;
    map->eotf(map->src_white, 0, rgb);
    ff_matrix_mul_3x3_vec(linear, rgb, map->matrix);
    for (int i = 0; i < 3; i++)
        rgb[i] = FFMAX(linear[i], 0);
    map->eotf_inv(map->dst_white, 0, rgb);
    for (int i = 0; i < 3; i++)
        rgb[i] = av_clipd(rgb[i], 0, 1);
}

/* Scale and offset of limited range, or of chroma, for values from 0 to 1 */
static void get_range(const FFDrawContext *draw, int component, double *scale, double *offset)
{
    const int is_rgb = !!(draw->desc->flags & AV_PIX_FMT_FLAG_RGB);
    const int chroma = !is_rgb && component > 0;
    const int depth  = draw->desc->comp[0].depth;
    /* One step of the 8-bit values limited range is defined with */
    const double step = (double)(1 << (depth - 8)) / ((1 << depth) - 1);

    *scale  = draw->range != AVCOL_RANGE_MPEG ? 1 : (chroma ? 224 : 219) * step;
    *offset = chroma ? 128 * step : draw->range == AVCOL_RANGE_MPEG ? 16 * step : 0;
}

/* Convert to the format of the video */
static void encode_color(const FFDrawContext *draw, double color[3])
{
    double scale, offset;

    if (!(draw->desc->flags & AV_PIX_FMT_FLAG_RGB)) {
        const double rgb[3] = { color[0], color[1], color[2] };
        ff_matrix_mul_3x3_vec(color, rgb, draw->rgb2yuv);
    }
    for (int i = 0; i < 3; i++) {
        get_range(draw, i, &scale, &offset);
        color[i] = color[i] * scale + offset;
    }
}

/* Get the RGB values which are displayed if colors are converted with the matrix of the
 * script, but the video uses another one. */
static void apply_matrix(const AssContext *ass, double rgb[3])
{
    double yuv[3], scale, offset;

    if (ass->draw.desc->flags & AV_PIX_FMT_FLAG_RGB)
        return;
    memcpy(yuv, rgb, sizeof(yuv));
    encode_color(&ass->draw, yuv);
    for (int i = 0; i < 3; i++) {
        get_range(&ass->video_draw, i, &scale, &offset);
        yuv[i] = (yuv[i] - offset) / scale;
    }
    ff_matrix_mul_3x3_vec(rgb, yuv, ass->yuv2rgb);
    for (int i = 0; i < 3; i++)
        rgb[i] = av_clipd(rgb[i], 0, 1);
}

/* Convert colors to the format of the video, so that nothing except for blending
 * has to be done for each pixel. This is possible as the last step is affine. */
static void convert_color(float rgb[3], ASS_ColorSource source,
                          ASS_RegionRole role, void *data)
{
    const AssContext *ass = data;
    const int hdr_script = is_hdr_script(ass->track);
    const int hdr_video  = is_hdr(ass->trc);
    const int is_script  = source == ASS_COLOR_SCRIPT &&
                           (!hdr_script || role == ASS_ROLE_TYPESETTING);
    const FFDrawContext *draw = &ass->video_draw;
    double color[3];

    if (is_script && hdr_script && !hdr_video)
        ass_track_color_to_sdr(ass->track, rgb);
    for (int i = 0; i < 3; i++)
        color[i] = rgb[i];

    if (is_script && !hdr_script && !hdr_video && !is_generic_script(ass->track))
        draw = &ass->draw;
    else if (is_script && hdr_video && has_matrix(ass->track))
        apply_matrix(ass, color);
    map_color(is_script ? &ass->script_map : &ass->sdr_map, color);
    encode_color(draw, color);

    for (int i = 0; i < 3; i++)
        rgb[i] = color[i];
}

/* Read the color properties of a frame, and decide whether to use the compositor */
static int update_colors(AVFilterContext *ctx, const AVFrame *frame)
{
    AssContext *ass = ctx->priv;
    const AVFilterLink *inlink = ctx->inputs[0];
    enum AVColorPrimaries primaries = frame->color_primaries;
    enum AVColorTransferCharacteristic trc = frame->color_trc;
    const int hdr_script = is_hdr_script(ass->track);
    const int generic = is_generic_script(ass->track);
    double white = ass->track->ReferenceWhite;
    int compositing = 1, ret;

    if (!av_csp_itu_eotf(trc) || !av_csp_itu_eotf_inv(trc))
        trc = AVCOL_TRC_BT709;
    if (!av_csp_primaries_desc_from_id(primaries))
        primaries = is_hdr(trc) ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
    if (ass->colors_configured && trc == ass->trc && primaries == ass->primaries)
        return 0;

    ret = ff_draw_init2(&ass->video_draw, inlink->format, inlink->colorspace,
                        inlink->color_range, inlink->alpha_mode, 0);
    if (ret < 0) {
        /* For other scripts, only colors of fonts are missing */
        const int level = ass->use_compositor > 0 ? AV_LOG_ERROR :
                          is_hdr(trc) || hdr_script || generic ? AV_LOG_WARNING : AV_LOG_VERBOSE;
        av_log(ctx, level, "Colors can't be converted to the color space of the video.\n");
        if (ass->use_compositor > 0)
            return ret;
        compositing = 0;
    } else if (!(ass->video_draw.desc->flags & AV_PIX_FMT_FLAG_RGB)) {
        ff_matrix_invert_3x3(ass->video_draw.rgb2yuv, ass->yuv2rgb);
    }
    if (compositing && !ass->compositor && (ret = create_compositor(ass)) < 0)
        return ret;
    ass_track_set_feature(ass->track, ASS_FEATURE_COLOR_GLYPHS, compositing && ass->color_glyphs);

    ass->primaries         = primaries;
    ass->trc               = trc;
    ass->compositing       = compositing;
    ass->colors_configured = 1;
    if (!compositing)
        return 0;

    white = white ? av_clipd(white, 1, 10000) : 203;
    ass->script_map.enabled = ass->sdr_map.enabled = 0;
    if (is_hdr(trc)) {
        set_color_map(&ass->script_map, get_script_trc(ass->track),
                      get_script_primaries(ass->track), trc, primaries, white);
        set_color_map(&ass->sdr_map, AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709,
                      trc, primaries, white);
    } else if (hdr_script) {
        /* After ass_track_color_to_sdr(). SDR curves are treated as the same, like for
         * other scripts. */
        set_color_map(&ass->script_map, AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709,
                      AVCOL_TRC_IEC61966_2_1, primaries, 1);
    } else if (generic) {
        const int linear = ass->track->TransferFunction == ASS_TRANSFER_LINEAR;
        set_color_map(&ass->script_map, linear ? AVCOL_TRC_LINEAR : AVCOL_TRC_IEC61966_2_1,
                      get_script_primaries(ass->track), AVCOL_TRC_IEC61966_2_1, primaries, 1);
        set_color_map(&ass->sdr_map, AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709,
                      AVCOL_TRC_IEC61966_2_1, primaries, 1);
    }
    ass_compositor_set_color_func(ass->compositor, convert_color, ass);
    return 0;
}
#endif

static int config_input(AVFilterLink *inlink)
{
    AVFilterContext *ctx = inlink->dst;
    AssContext *ass = ctx->priv;
    int ret;

    ret = ff_draw_init2(&ass->draw, inlink->format,
                        ass_get_color_space(ass->track->YCbCrMatrix, inlink->colorspace),
                        ass_get_color_range(ass->track->YCbCrMatrix, inlink->color_range),
                        inlink->alpha_mode, ass->alpha ? FF_DRAW_PROCESS_ALPHA : 0);
    if (ret < 0) {
        av_log(ctx, AV_LOG_ERROR, "Failed to initialize FFDrawContext\n");
        return ret;
    }

#if HAVE_ASS_COMPOSITOR
    /* This can also be a new track */
    ass->colors_configured = 0;
    if (ass->reference_white)
        ass->track->ReferenceWhite = ass->reference_white;
#endif

    ass_set_frame_size  (ass->renderer, inlink->w, inlink->h);
    if (ass->original_w && ass->original_h) {
        ass_set_pixel_aspect(ass->renderer, (double)inlink->w / inlink->h /
                             ((double)ass->original_w / ass->original_h));
        ass_set_storage_size(ass->renderer, ass->original_w, ass->original_h);
    } else
        ass_set_storage_size(ass->renderer, inlink->w, inlink->h);

    if (ass->shaping != -1)
        ass_set_shaper(ass->renderer, ass->shaping);

    return 0;
}

/* libass stores an RGBA color in the format RRGGBBTT, where TT is the transparency level */
#define AR(c)  ( (c)>>24)
#define AG(c)  (((c)>>16)&0xFF)
#define AB(c)  (((c)>>8) &0xFF)
#define AA(c)  ((0xFF-(c)) &0xFF)

static void overlay_ass_image(AssContext *ass, AVFrame *picref,
                              const ASS_Image *image)
{
    for (; image; image = image->next) {
        uint8_t rgba_color[] = {AR(image->color), AG(image->color), AB(image->color), AA(image->color)};
        FFDrawColor color;
        ff_draw_color(&ass->draw, &color, rgba_color);
        ff_blend_mask(&ass->draw, &color,
                      picref->data, picref->linesize,
                      picref->width, picref->height,
                      image->bitmap, image->stride, image->w, image->h,
                      3, 0, image->dst_x, image->dst_y);
    }
}

#if HAVE_ASS_COMPOSITOR
/* Get the number of transparent pixels at the start of all given rows, as a multiple
 * of 8. Colors are premultiplied, so there is nothing but zeros. */
static int count_transparent(const uint8_t *src, ptrdiff_t stride, int w, int h)
{
    int x;

    for (x = 0; x + 8 <= w; x += 8) {
        uint64_t any = 0;
        for (int y = 0; y < h; y++)
            for (int i = 0; i < 8; i++)
                any |= AV_RN64(src + y * stride + 8 * (x + i));
        if (any)
            break;
    }
    return x;
}

/* Blend some rows of a region with one component of the video */
static void blend_component(const FFDrawContext *draw, AVFrame *frame, const ASS_Region *r,
                            int c, int y_start, int y_end)
{
    const AVPixFmtDescriptor *desc = draw->desc;
    const AVComponentDescriptor *comp = &desc->comp[c];
    const int is_alpha = (desc->flags & AV_PIX_FMT_FLAG_ALPHA) && c == desc->nb_components - 1;
    const int src_comp = is_alpha ? 3 : c;
    const int hsub = draw->hsub[comp->plane], vsub = draw->vsub[comp->plane];
    const int shift = hsub + vsub;
    const unsigned max = (1 << comp->depth) - 1;
    const uint32_t round = 65535U << shift >> 1;
    const int x_end = r->dst_x + r->w;

    for (int y = y_start >> vsub; y << vsub < y_end; y++) {
        uint8_t *dst = frame->data[comp->plane] + y * frame->linesize[comp->plane] + comp->offset;
        const int y0 = FFMAX(y << vsub, y_start), y1 = FFMIN((y + 1) << vsub, y_end);
        const uint8_t *rows = (const uint8_t *)r->bitmap + (ptrdiff_t)(y0 - r->dst_y) * r->stride;

        for (int x = r->dst_x >> hsub; x << hsub < x_end; x++) {
            const int x0 = FFMAX(x << hsub, r->dst_x), x1 = FFMIN((x + 1) << hsub, x_end);
            uint8_t *out = dst + x * comp->step;
            uint32_t val = 0, alpha = 0;

            for (int i = 0; i < y1 - y0; i++) {
                const uint16_t *src = (const uint16_t *)(rows + i * (ptrdiff_t)r->stride) +
                                      4 * (x0 - r->dst_x);
                for (int sx = x0; sx < x1; sx++, src += 4) {
                    val   += src[src_comp];
                    alpha += src[3];
                }
            }
            if (!alpha) {
                x += count_transparent(rows + 8 * (x1 - r->dst_x), r->stride,
                                       x_end - x1, y1 - y0) >> hsub;
                continue;
            }

            /* Dividing by a constant is much faster */
            const uint32_t rest = (65535U << shift) - alpha;
            if (comp->depth > 8)
                AV_WL16(out, (uint32_t)(((uint64_t)(AV_RL16(out) >> comp->shift) * rest +
                                         (uint64_t)val * max + round) >> shift) / 65535 << comp->shift);
            else
                *out = ((*out * rest + val * max + round) >> shift) / 65535;
        }
    }
}

static void blend_region(const FFDrawContext *draw, AVFrame *frame, const ASS_Region *r)
{
    const int has_alpha = !!(draw->desc->flags & AV_PIX_FMT_FLAG_ALPHA);
    const int nb_comp = draw->desc->nb_components - (has_alpha && !(draw->flags & FF_DRAW_PROCESS_ALPHA));
    const int y_end = r->dst_y + r->h;

    /* Large regions don't fit into the cache, so don't read all of it for each component.
     * This is a multiple of the height of all chroma samples. */
    for (int y = r->dst_y & ~15; y < y_end; y += 16)
        for (int c = 0; c < nb_comp; c++)
            blend_component(draw, frame, r, c, FFMAX(y, r->dst_y), FFMIN(y + 16, y_end));
}

static int draw_compositor(AVFilterContext *ctx, AVFrame *picref, double time_ms,
                           int *detect_change)
{
    AssContext *ass = ctx->priv;
    const ASS_Frame *frame = ass_compositor_render(ass->compositor, ass->track, time_ms, detect_change);

    if (!frame)
        return AVERROR(ENOMEM);
    for (const ASS_Region *r = frame->regions; r; r = r->next)
        blend_region(&ass->draw, picref, r);
    ass_frame_unref(frame);
    return 0;
}
#endif

/* Warn about frames for which colors are going to be wrong */
static void check_frame(AVFilterContext *ctx, const AVFrame *frame)
{
    AssContext *ass = ctx->priv;

    if (ass->warned)
        return;
    if (frame->color_trc == AVCOL_TRC_UNSPECIFIED &&
        av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA)) {
        av_log(ctx, AV_LOG_WARNING, "This Dolby Vision video has to be converted before drawing "
               "subtitles, for example with the filter libplacebo.\n");
        ass->warned = 1;
    }
#if !HAVE_ASS_COMPOSITOR
    if (ass->use_compositor && is_hdr(frame->color_trc)) {
        av_log(ctx, AV_LOG_WARNING, "This version of libass has no compositor, so colors and "
               "brightness of subtitles are wrong in HDR video.\n");
        ass->warned = 1;
    }
#endif
}

static int filter_frame(AVFilterLink *inlink, AVFrame *picref)
{
    AVFilterContext *ctx = inlink->dst;
    AVFilterLink *outlink = ctx->outputs[0];
    AssContext *ass = ctx->priv;
    int detect_change = 0, drawn = 0;
    double time_ms = picref->pts * av_q2d(inlink->time_base) * 1000;

    check_frame(ctx, picref);

#if HAVE_ASS_COMPOSITOR
    if (ass->use_compositor) {
        int ret = update_colors(ctx, picref);
        if (ret >= 0 && ass->compositing)
            ret = draw_compositor(ctx, picref, time_ms, &detect_change);
        if (ret < 0) {
            av_frame_free(&picref);
            return ret;
        }
        drawn = ass->compositing;
    }
#endif

    if (!drawn) {
        ASS_Image *image = ass_render_frame(ass->renderer, ass->track, time_ms, &detect_change);
        overlay_ass_image(ass, picref, image);
    }

    if (detect_change)
        av_log(ctx, AV_LOG_DEBUG, "Change happened at time ms:%f\n", time_ms);

    return ff_filter_frame(outlink, picref);
}

static const AVFilterPad ass_inputs[] = {
    {
        .name             = "default",
        .type             = AVMEDIA_TYPE_VIDEO,
        .flags            = AVFILTERPAD_FLAG_NEEDS_WRITABLE,
        .filter_frame     = filter_frame,
        .config_props     = config_input,
    },
};

#if CONFIG_ASS_FILTER

static const AVOption ass_options[] = {
    COMMON_OPTIONS
    SHAPING_OPTIONS
    {"script", "set the ASS script to render instead of reading a file", OFFSET(script), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, FLAGS | AV_OPT_FLAG_RUNTIME_PARAM },
    {NULL},
};

AVFILTER_DEFINE_CLASS(ass);

static int read_track(AVFilterContext *ctx)
{
    AssContext *ass = ctx->priv;
    ASS_Track *track = ass->script ? ass_read_memory(ass->library, ass->script, strlen(ass->script), NULL)
                                   : ass_read_file(ass->library, ass->filename, NULL);

    if (!track) {
        av_log(ctx, AV_LOG_ERROR, "Could not create a libass track from %s\n",
               ass->filename ? ass->filename : "the script");
        return AVERROR(EINVAL);
    }
    if (ass->track)
        ass_free_track(ass->track);
    ass->track = track;
    return 0;
}

static av_cold int init_ass(AVFilterContext *ctx)
{
    AssContext *ass = ctx->priv;
    int ret;

    if (!ass->filename == !ass->script) {
        av_log(ctx, AV_LOG_ERROR, "Exactly one of filename and script must be set\n");
        return AVERROR(EINVAL);
    }
    ret = init(ctx);
    if (ret < 0)
        return ret;

    /* Initialize fonts */
    ass_set_fonts(ass->renderer, NULL, NULL, 1, NULL, 1);

    return read_track(ctx);
}

static int process_command(AVFilterContext *ctx, const char *cmd, const char *arg,
                           char *res, int res_len, int flags)
{
    int ret = ff_filter_process_command(ctx, cmd, arg, res, res_len, flags);

    if (ret < 0 || (ret = read_track(ctx)) < 0)
        return ret;
    return config_input(ctx->inputs[0]);
}

const FFFilter ff_vf_ass = {
    .p.name        = "ass",
    .p.description = NULL_IF_CONFIG_SMALL("Render ASS subtitles onto input video using the libass library."),
    .p.priv_class  = &ass_class,
    .priv_size     = sizeof(AssContext),
    .init          = init_ass,
    .uninit        = uninit,
    FILTER_INPUTS(ass_inputs),
    FILTER_OUTPUTS(ff_video_default_filterpad),
    FILTER_QUERY_FUNC2(query_formats),
    .process_command = process_command,
};
#endif

#if CONFIG_SUBTITLES_FILTER

static const AVOption subtitles_options[] = {
    COMMON_OPTIONS
    {"charenc",      "set input character encoding", OFFSET(charenc),      AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, FLAGS},
    {"stream_index", "set stream index",             OFFSET(stream_index), AV_OPT_TYPE_INT,    { .i64 = -1 }, -1,       INT_MAX,  FLAGS},
    {"si",           "set stream index",             OFFSET(stream_index), AV_OPT_TYPE_INT,    { .i64 = -1 }, -1,       INT_MAX,  FLAGS},
    {"force_style",  "force subtitle style",         OFFSET(force_style),  AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, FLAGS},
#if FF_ASS_FEATURE_WRAP_UNICODE
    {"wrap_unicode", "break lines according to the Unicode Line Breaking Algorithm", OFFSET(wrap_unicode), AV_OPT_TYPE_BOOL, { .i64 = -1 }, -1, 1, FLAGS },
#endif
    SHAPING_OPTIONS
    {NULL},
};

static const char * const font_mimetypes[] = {
    "font/ttf",
    "font/otf",
    "font/sfnt",
    "font/woff",
    "font/woff2",
    "application/font-sfnt",
    "application/font-woff",
    "application/x-truetype-font",
    "application/vnd.ms-opentype",
    "application/x-font-ttf",
    NULL
};

static int attachment_is_font(AVStream * st)
{
    const AVDictionaryEntry *tag = NULL;
    int n;

    tag = av_dict_get(st->metadata, "mimetype", NULL, AV_DICT_MATCH_CASE);

    if (tag) {
        for (n = 0; font_mimetypes[n]; n++) {
            if (av_strcasecmp(font_mimetypes[n], tag->value) == 0)
                return 1;
        }
    }
    return 0;
}

AVFILTER_DEFINE_CLASS(subtitles);

static av_cold int init_subtitles(AVFilterContext *ctx)
{
    int j, ret, sid;
    int k = 0;
    AVDictionary *codec_opts = NULL;
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec_ctx = NULL;
    const AVCodec *dec;
    const AVCodecDescriptor *dec_desc;
    AVStream *st;
    AVPacket pkt;
    AssContext *ass = ctx->priv;

    if (!ass->filename) {
        av_log(ctx, AV_LOG_ERROR, "No filename provided!\n");
        return AVERROR(EINVAL);
    }

    /* Init libass */
    ret = init(ctx);
    if (ret < 0)
        return ret;
    ass->track = ass_new_track(ass->library);
    if (!ass->track) {
        av_log(ctx, AV_LOG_ERROR, "Could not create a libass track\n");
        return AVERROR(EINVAL);
    }

    /* Open subtitles file */
    ret = avformat_open_input(&fmt, ass->filename, NULL, NULL);
    if (ret < 0) {
        av_log(ctx, AV_LOG_ERROR, "Unable to open %s\n", ass->filename);
        goto end;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0)
        goto end;

    /* Locate subtitles stream */
    if (ass->stream_index < 0)
        ret = av_find_best_stream(fmt, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);
    else {
        ret = -1;
        if (ass->stream_index < fmt->nb_streams) {
            for (j = 0; j < fmt->nb_streams; j++) {
                if (fmt->streams[j]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                    if (ass->stream_index == k) {
                        ret = j;
                        break;
                    }
                    k++;
                }
            }
        }
    }

    if (ret < 0) {
        av_log(ctx, AV_LOG_ERROR, "Unable to locate subtitle stream in %s\n",
               ass->filename);
        goto end;
    }
    sid = ret;
    st = fmt->streams[sid];

    /* Load attached fonts */
    for (j = 0; j < fmt->nb_streams; j++) {
        AVStream *st = fmt->streams[j];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT &&
            attachment_is_font(st)) {
            const AVDictionaryEntry *tag = NULL;
            tag = av_dict_get(st->metadata, "filename", NULL,
                              AV_DICT_MATCH_CASE);

            if (tag) {
                av_log(ctx, AV_LOG_DEBUG, "Loading attached font: %s\n",
                       tag->value);
                ass_add_font(ass->library, tag->value,
                             st->codecpar->extradata,
                             st->codecpar->extradata_size);
            } else {
                av_log(ctx, AV_LOG_WARNING,
                       "Font attachment has no filename, ignored.\n");
            }
        }
    }

    /* Initialize fonts */
    ass_set_fonts(ass->renderer, NULL, NULL, 1, NULL, 1);

    /* Open decoder */
    dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        av_log(ctx, AV_LOG_ERROR, "Failed to find subtitle codec %s\n",
               avcodec_get_name(st->codecpar->codec_id));
        ret = AVERROR_DECODER_NOT_FOUND;
        goto end;
    }
    dec_desc = avcodec_descriptor_get(st->codecpar->codec_id);
    if (dec_desc && !(dec_desc->props & AV_CODEC_PROP_TEXT_SUB)) {
        av_log(ctx, AV_LOG_ERROR,
               "Only text based subtitles are currently supported\n");
        ret = AVERROR_PATCHWELCOME;
        goto end;
    }
    if (ass->charenc)
        av_dict_set(&codec_opts, "sub_charenc", ass->charenc, 0);

    dec_ctx = avcodec_alloc_context3(dec);
    if (!dec_ctx) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    ret = avcodec_parameters_to_context(dec_ctx, st->codecpar);
    if (ret < 0)
        goto end;

    /*
     * This is required by the decoding process in order to rescale the
     * timestamps: in the current API the decoded subtitles have their pts
     * expressed in AV_TIME_BASE, and thus the lavc internals need to know the
     * stream time base in order to achieve the rescaling.
     *
     * That API is old and needs to be reworked to match behaviour with A/V.
     */
    dec_ctx->pkt_timebase = st->time_base;

    ret = avcodec_open2(dec_ctx, NULL, &codec_opts);
    if (ret < 0)
        goto end;

#if FF_ASS_FEATURE_WRAP_UNICODE
    /* Don't overwrite wrap automatically for native ASS */
    if (ass->wrap_unicode == -1)
        ass->wrap_unicode = st->codecpar->codec_id != AV_CODEC_ID_ASS;
    if (ass->wrap_unicode) {
        ret = ass_track_set_feature(ass->track, ASS_FEATURE_WRAP_UNICODE, 1);
        if (ret < 0)
            av_log(ctx, AV_LOG_WARNING,
                   "libass wasn't built with ASS_FEATURE_WRAP_UNICODE support\n");
    }
#endif

    if (ass->force_style) {
        char **list = NULL;
        char *temp = NULL;
        char *ptr = av_strtok(ass->force_style, ",", &temp);
        int i = 0;
        while (ptr) {
            av_dynarray_add(&list, &i, ptr);
            if (!list) {
                ret = AVERROR(ENOMEM);
                goto end;
            }
            ptr = av_strtok(NULL, ",", &temp);
        }
        av_dynarray_add(&list, &i, NULL);
        if (!list) {
            ret = AVERROR(ENOMEM);
            goto end;
        }
        ass_set_style_overrides(ass->library, list);
        av_free(list);
    }
    /* Decode subtitles and push them into the renderer (libass) */
    if (dec_ctx->subtitle_header)
        ass_process_codec_private(ass->track,
                                  dec_ctx->subtitle_header,
                                  dec_ctx->subtitle_header_size);
    while (av_read_frame(fmt, &pkt) >= 0) {
        int i, got_subtitle;
        AVSubtitle sub = {0};

        if (pkt.stream_index == sid) {
            ret = avcodec_decode_subtitle2(dec_ctx, &sub, &got_subtitle, &pkt);
            if (ret < 0) {
                av_log(ctx, AV_LOG_WARNING, "Error decoding: %s (ignored)\n",
                       av_err2str(ret));
            } else if (got_subtitle) {
                const int64_t start_time = av_rescale_q(sub.pts, AV_TIME_BASE_Q, av_make_q(1, 1000));
                const int64_t duration   = sub.end_display_time;
                for (i = 0; i < sub.num_rects; i++) {
                    char *ass_line = sub.rects[i]->ass;
                    if (!ass_line)
                        break;
                    ass_process_chunk(ass->track, ass_line, strlen(ass_line),
                                      start_time, duration);
                }
            }
        }
        av_packet_unref(&pkt);
        avsubtitle_free(&sub);
    }

end:
    av_dict_free(&codec_opts);
    avcodec_free_context(&dec_ctx);
    avformat_close_input(&fmt);
    return ret;
}

const FFFilter ff_vf_subtitles = {
    .p.name        = "subtitles",
    .p.description = NULL_IF_CONFIG_SMALL("Render text subtitles onto input video using the libass library."),
    .p.priv_class  = &subtitles_class,
    .priv_size     = sizeof(AssContext),
    .init          = init_subtitles,
    .uninit        = uninit,
    FILTER_INPUTS(ass_inputs),
    FILTER_OUTPUTS(ff_video_default_filterpad),
    FILTER_QUERY_FUNC2(query_formats),
};
#endif
