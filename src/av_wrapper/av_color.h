#pragma once

#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

// Color description of a video frame, as signalled by the file / decoder.
struct AvColorInfo {
	AVColorSpace space = AVCOL_SPC_UNSPECIFIED;
	AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
	AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED;
	AVColorTransferCharacteristic trc = AVCOL_TRC_UNSPECIFIED;

	bool operator==(const AvColorInfo &) const = default;
	[[nodiscard]] std::string to_string() const;
};

// Read the color description from the frame, falling back to the codec context for unset fields.
AvColorInfo av_get_color_info(const AVFrame *frame, const AVCodecContext *codec = nullptr);

// Replace unspecified fields with sensible guesses (similar to mpv's heuristics).
AvColorInfo av_resolve_color_info(AvColorInfo info, int width, int height);

// Push constant block of the YUV -> RGB conversion shaders, see YUV_TO_RGB_GLSL in shaders.cpp.
struct AvYuvToRgbParams {
	float r[4];
	float g[4];
	float b[4];
	float offset[4];
};
static_assert(sizeof(AvYuvToRgbParams) == 64);

// info must be resolved (see av_resolve_color_info).
AvYuvToRgbParams av_yuv_to_rgb_params(const AvColorInfo &info, AVPixelFormat pixel_format);
