#include "av_color.h"

extern "C" {
#include <libavutil/pixdesc.h>
}

namespace {

const char *name_or(const char *name, const char *fallback = "unknown") {
	return name ? name : fallback;
}

// How the shader sees a sample: the significant bit depth, how far the value is shifted up
// inside its container (e.g. P010 stores 10 bit MSB-aligned in 16 bit) and the divisor the
// shader effectively normalizes by.
struct SampleEncoding {
	int bits = 8;
	int shift = 0;
	double max = 255.0;
};

SampleEncoding sample_encoding(AVPixelFormat pixel_format) {
	switch (pixel_format) {
		case AV_PIX_FMT_YUV420P:
		case AV_PIX_FMT_NV12:
			return { 8, 0, 255.0 };
		case AV_PIX_FMT_P010LE:
			// R16_UNORM texture, 10 bit stored in the upper bits
			return { 10, 6, 65535.0 };
		case AV_PIX_FMT_P016LE:
			// R16_UNORM texture
			return { 16, 0, 65535.0 };
		case AV_PIX_FMT_YUV420P10LE:
			// shader reassembles the 10 bit value and divides by 1023
			return { 10, 0, 1023.0 };
		default:
			return {};
	}
}

struct LumaCoeffs {
	double kr, kb;
};

LumaCoeffs luma_coeffs(AVColorSpace space) {
	switch (space) {
		case AVCOL_SPC_BT470BG:
		case AVCOL_SPC_SMPTE170M:
			return { 0.299, 0.114 };
		case AVCOL_SPC_FCC:
			return { 0.30, 0.11 };
		case AVCOL_SPC_SMPTE240M:
			return { 0.212, 0.087 };
		case AVCOL_SPC_BT2020_NCL:
		case AVCOL_SPC_BT2020_CL: // CL is approximated with the NCL matrix
			return { 0.2627, 0.0593 };
		case AVCOL_SPC_BT709:
		default:
			return { 0.2126, 0.0722 };
	}
}

} // namespace

std::string AvColorInfo::to_string() const {
	return std::string("space=") + name_or(av_color_space_name(space)) +
			" range=" + name_or(av_color_range_name(range)) +
			" primaries=" + name_or(av_color_primaries_name(primaries)) +
			" trc=" + name_or(av_color_transfer_name(trc));
}

AvColorInfo av_get_color_info(const AVFrame *frame, const AVCodecContext *codec) {
	AvColorInfo info;
	if (frame) {
		info.space = frame->colorspace;
		info.range = frame->color_range;
		info.primaries = frame->color_primaries;
		info.trc = frame->color_trc;
	}
	if (codec) {
		if (info.space == AVCOL_SPC_UNSPECIFIED)
			info.space = codec->colorspace;
		if (info.range == AVCOL_RANGE_UNSPECIFIED)
			info.range = codec->color_range;
		if (info.primaries == AVCOL_PRI_UNSPECIFIED)
			info.primaries = codec->color_primaries;
		if (info.trc == AVCOL_TRC_UNSPECIFIED)
			info.trc = codec->color_trc;
	}
	return info;
}

AvColorInfo av_resolve_color_info(AvColorInfo info, int width, int height) {
	if (info.range == AVCOL_RANGE_UNSPECIFIED) {
		// YUV video is limited range unless signalled otherwise
		info.range = AVCOL_RANGE_MPEG;
	}

	if (info.space == AVCOL_SPC_UNSPECIFIED || info.space == AVCOL_SPC_RESERVED) {
		if (info.primaries == AVCOL_PRI_BT2020 ||
				info.trc == AVCOL_TRC_SMPTE2084 ||
				info.trc == AVCOL_TRC_ARIB_STD_B67 ||
				info.trc == AVCOL_TRC_BT2020_10 ||
				info.trc == AVCOL_TRC_BT2020_12) {
			info.space = AVCOL_SPC_BT2020_NCL;
		} else if (info.primaries == AVCOL_PRI_BT709) {
			info.space = AVCOL_SPC_BT709;
		} else if (info.primaries == AVCOL_PRI_SMPTE170M || info.primaries == AVCOL_PRI_BT470BG) {
			info.space = AVCOL_SPC_BT470BG;
		} else if (width >= 1280 || height > 576) {
			// HD and above (works for portrait videos too)
			info.space = AVCOL_SPC_BT709;
		} else {
			info.space = AVCOL_SPC_BT470BG;
		}
	}
	return info;
}

AvYuvToRgbParams av_yuv_to_rgb_params(const AvColorInfo &info, AVPixelFormat pixel_format) {
	const auto enc = sample_encoding(pixel_format);
	const double step = static_cast<double>(1 << (enc.bits - 8)) * static_cast<double>(1 << enc.shift);
	const double code_max = static_cast<double>((1LL << enc.bits) - 1) * static_cast<double>(1 << enc.shift);

	double y_offset, y_scale, c_offset, c_scale;
	c_offset = 128.0 * step / enc.max;
	if (info.range == AVCOL_RANGE_JPEG) {
		y_offset = 0.0;
		y_scale = enc.max / code_max;
		c_scale = enc.max / code_max;
	} else {
		y_offset = 16.0 * step / enc.max;
		y_scale = enc.max / (219.0 * step);
		c_scale = enc.max / (224.0 * step);
	}

	const auto [kr, kb] = luma_coeffs(info.space);
	const double kg = 1.0 - kr - kb;

	// rows: R, G, B; columns: Y, Cb, Cr
	const double m[3][3] = {
		{ 1.0, 0.0, 2.0 * (1.0 - kr) },
		{ 1.0, -2.0 * kb * (1.0 - kb) / kg, -2.0 * kr * (1.0 - kr) / kg },
		{ 1.0, 2.0 * (1.0 - kb), 0.0 },
	};
	const double col_scale[3] = { y_scale, c_scale, c_scale };

	AvYuvToRgbParams params{};
	float *rows[3] = { params.r, params.g, params.b };
	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) {
			rows[row][col] = static_cast<float>(m[row][col] * col_scale[col]);
		}
	}
	params.offset[0] = static_cast<float>(y_offset);
	params.offset[1] = static_cast<float>(c_offset);
	params.offset[2] = static_cast<float>(c_offset);
	return params;
}
