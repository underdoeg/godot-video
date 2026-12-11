#pragma once

#include "av_codecs.h"
#include "av_color.h"
#include "av_helpers.h"

#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>

#include <functional>
#include <iostream>
#include <mutex>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixfmt.h>
#include <libswresample/swresample.h>
}

struct AvVideoInfo {
	AVPixelFormat pixel_format = AV_PIX_FMT_NONE;
	int width = 0;
	int height = 0;
	double frame_rate = 0.0;
	std::string codec_name = "";
	// std::string codec;
};

struct AvAudioInfo {
	AVSampleFormat sample_format = AV_SAMPLE_FMT_NONE;
	int num_channels = 0;
	int sample_rate = 0;
	std::string codec_name = "";
};

struct AvFileInfo {
	bool valid = false;
	double duration_millis = 0;
	AvVideoInfo video{};
	AvAudioInfo audio{};
};

struct AvWrapperLog {
	std::function<void(const char *)> _verbose = [](const char *st) { std::cout << st << std::endl; };
	std::function<void(const char *)> _info = [](const char *st) { std::cout << st << std::endl; };
	std::function<void(const char *)> _warn = [](const char *st) { std::cout << st << std::endl; };
	std::function<void(const char *)> _error = [](const char *st) { std::cerr << st << std::endl; };
	template <typename T>
	static std::string format_argument(T &&arg) {
		std::ostringstream stream;
		using ValueType = std::remove_cvref_t<T>;
		if constexpr (std::is_enum_v<ValueType>) {
			stream << static_cast<std::underlying_type_t<ValueType>>(arg);
		} else {
			stream << std::forward<T>(arg);
		}
		return stream.str();
	}

	template <typename... Args>
	static std::string format_message(const char *format, Args &&...args) {
		const std::array<std::string, sizeof...(Args)> values{ format_argument(std::forward<Args>(args))... };
		std::string message;
		auto value_index = std::size_t{ 0 };
		for (auto current = format; *current; ++current) {
			if (*current == '{' && current[1] == '}' && value_index < values.size()) {
				message += values[value_index++];
				++current;
			} else {
				message += *current;
			}
		}
		return message;
	}

	template <typename... Args>
	void verbose(const char *format, Args &&...args) const {
		const auto message = format_message(format, std::forward<Args>(args)...);
		_verbose(message.c_str());

	}

	template <typename... Args>
	void info(const char *format, Args &&...args) const {
		const auto message = format_message(format, std::forward<Args>(args)...);
		_info(message.c_str());
	}

	template <typename... Args>
	void warn(const char *format, Args &&...args) const {
		const auto message = format_message(format, std::forward<Args>(args)...);
		_warn(message.c_str());
	}

	template <typename... Args>
	void error(const char *format, Args &&...args) const {
		const auto message = format_message(format, std::forward<Args>(args)...);
		_error(message.c_str());
	}
};

enum AvVideoFrameType {
	VK_BUFFER,
	HW_BUFFER,
	SW_BUFFER,
	UNKNOWN
};

struct AvBaseFrame {
	AvFramePtr frame;
	std::chrono::milliseconds millis;
};

struct AvVideoFrame : AvBaseFrame {
	AvVideoFrameType type = UNKNOWN;
	AvColorInfo color{};
	[[nodiscard]] AvVideoFrame copy(const AvFramePtr &av_frame = av_frame_ptr()) const;
};

struct AvAudioFrame : AvBaseFrame {
	int byte_size = 0;
	[[nodiscard]] AvAudioFrame copy(const AvFramePtr &av_frame = av_frame_ptr()) const;
};

struct AvWrapperOutputSettings {
	bool video_hw_enabled = true;
	AVHWDeviceType video_hw_type = AV_HWDEVICE_TYPE_NONE;
	AVBufferRef *video_hw_device = nullptr;

	int frame_buffer_size = 10;
	AVSampleFormat audio_sample_fmt = AV_SAMPLE_FMT_FLT;
	int audio_sample_rate = 0;
};

struct AvPlayerEvents {
	std::function<void(const AvVideoFrame &)> video_frame;
	std::function<void(const AvAudioFrame &)> audio_frame;
	// std::function<void(const AvFileInfo &)> file_info;
	std::function<void()> end;
};

struct AvPlayerLoadSettings {
	std::string file_path;
	AvWrapperOutputSettings output{
		.video_hw_enabled = true,
		.video_hw_type = AV_HWDEVICE_TYPE_VAAPI
	};
	AvPlayerEvents events;
};

class AvPlayer {
public:
	using Clock = std::chrono::high_resolution_clock;

	enum Command {
		STOP = 0,
		PLAY = 1,
		PAUSE = 2,
		SHUTDOWN = 3,
	};

private:
	[[nodiscard]] bool ff_ok(int result, const std::string &prepend = "") const;

	std::deque<AvFramePtr> video_frames_to_reuse, audio_frames_to_reuse;
	AvFramePtr video_transfer_frame;

	AVFormatContext *fmt_ctx = nullptr;
	std::optional<int> video_stream_index, audio_stream_index;

	AVStream *video_stream = nullptr;
	AVStream *audio_stream = nullptr;

	AvCodecContextPtr video_codec = nullptr;
	AvCodecContextPtr audio_codec = nullptr;

	// AVBufferRef *video_hw_frames_ref = nullptr;

	std::atomic_int output_sample_rate = 0;
	SwrContext *audio_resampler = nullptr;

	std::optional<std::filesystem::path> filepath_loaded;

	AvFileInfo file_info;

	AvPlayerLoadSettings load_settings;
	AvWrapperOutputSettings output_settings, output_settings_requested;

	std::deque<AvVideoFrame> video_frames;
	std::deque<AvAudioFrame> audio_frames;
	AvPacketPtr packet = av_packet_ptr();

	void reset();
	void fill_file_info();

	bool waiting_for_init = false;
	AvCodecs::ResultType init();
	AvCodecs::ResultType init_video();
	AvCodecs::ResultType init_audio();
	AvCodecs::ResultType init_audio_resampler(AVChannelLayout *in_ch_layout = nullptr, AVSampleFormat in_sample_fmt = AVSampleFormat::AV_SAMPLE_FMT_NONE, int in_sample_rate = 0);
	AvCodecContextPtr create_video_codec_context();
	AvCodecContextPtr create_audio_codec_context();

	// these methods return true if the new frames should be displayed immediately
	bool read_next_frames();
	bool frame_received(const AvFramePtr &frame, int stream_index);
	bool audio_frame_received(const AvFramePtr &frame);
	bool video_frame_received(const AvFramePtr &frame);

	[[nodiscard]] bool frame_needs_emit(const AvBaseFrame &f) const;
	void emit_video_frame(const AvVideoFrame &frame);
	void emit_audio_frame(const AvAudioFrame &frame);
	void emit_frames();

	std::atomic_bool playing = false;
	std::atomic_bool paused = false;
	// std::atomic_int64_t duration_millis = 0;
	std::atomic_int64_t position_millis = 0;
	std::atomic_bool is_eof = false;

	std::atomic_bool ready_for_playback = false;
	std::optional<Clock::time_point> start_time = std::nullopt;
	Clock::time_point pause_time;

	[[nodiscard]] bool has_started() const {
		return start_time.has_value();
	}

	[[nodiscard]] size_t buffer_size() const {
		if (video_stream_index && audio_stream_index) {
			return std::min(video_frames.size(), audio_frames.size());
		}
		return video_frames.size();
	}

	std::array<Command, 16> command_queue;
	int num_commands = 0;
	std::mutex command_queue_mutex;
	void handle_commands();
	void add_command(Command command);

public:
	static AvCodecs codecs;
	AvWrapperLog log;

	explicit AvPlayer(AvWrapperLog log = AvWrapperLog()) :
			log(std::move(log)) {};

	~AvPlayer();

	AvFileInfo get_file_info() {
		return file_info;
	}

	AVCodecContext *get_video_codec_context() const {
		return video_codec.get();
	}

	void stop();
	void play();
	void set_paused(bool state);
	[[nodiscard]] bool is_playing() const {
		if (!playing || paused) {
			return false;
		}
		return true;
	}
	[[nodiscard]] bool is_paused() const {
		return playing && paused;
	}

	double position_seconds() {
		return position_millis / 1000.0;
	};
	void shutdown() {
		add_command(SHUTDOWN);
	}
	[[nodiscard]] double duration_seconds() const {
		return file_info.duration_millis / 1000.0;
	}
	int sample_rate() {
		return output_sample_rate;
	}
	bool load(const AvPlayerLoadSettings &settings = {});

	void fill_buffers();

	void process();
};
