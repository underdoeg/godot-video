#include "gav_playback.h"
#include "gav_settings.h"
#include "gav_singleton.h"
#include "vk_ctx.h"

#include <condition_variable>
#include <filesystem>

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rendering_server.hpp>

using namespace godot;

void GAVPlayback::_bind_methods() {
}

GAVPlayback::GAVPlayback() {
	if (gav_settings::verbose_logging()) {
		log.set_level(GAVLog::VERBOSE);
	}
	AvPlayer::codecs.set_reusing_enabled(gav_settings::reuse_decoders());
}
GAVPlayback::~GAVPlayback() {
	if (av) {
		log.info("destruct");
		av->shutdown();
	}
	thread_keep_running = false;
	if (thread.joinable()) {
		thread.join();
	}
}

bool GAVPlayback::load(const String &p_path) {
	threaded = gav_settings::use_threads();
	thread_keep_running = false;
	if (thread.joinable()) {
		thread.join();
	}

	keep_processing = true;

	auto path_global = ProjectSettings::get_singleton()->globalize_path(p_path);
	auto splits = path_global.split("/");
	log.set_name(splits[splits.size() - 1]);

	if (Engine::get_singleton()->is_editor_hint()) {
		auto thumb_path = av_thumbnail_path(path_global.ascii().ptr());
		auto img = Image::load_from_file(thumb_path.c_str());
		// img->load_from_file(thumb_path.c_str());
		thumb_texture = ImageTexture::create_from_image(img);
		return false;
	}

	// create av playback
	av = std::make_shared<AvPlayer>(AvWrapperLog{
			[&](const char *m) { log.verbose(m); },
			[&](const char *m) { log.info(m); },
			[&](const char *m) { log.warn(m); },
			[&](const char *m) { log.error(m); },
	});

	AvPlayerLoadSettings settings;
	settings.file_path = path_global.ascii().ptr();
	settings.output.frame_buffer_size = gav_settings::frame_buffer_size();
	if (gav_settings::use_vk_decoders()) {
		settings.output.video_hw_type = AV_HWDEVICE_TYPE_VULKAN;
		settings.output.video_hw_device_required = true;
		// attempt to create a hw device that uses the same as the godot rendering
		auto *rd = texture ? texture->get_conversion_rd() : nullptr;
		if (av_vk_video_supported(rd)) {
			settings.output.video_hw_device = av_vk_create_device(rd);
		}
		if (!settings.output.video_hw_device) {
			log.warn("Vulkan video decoding is unavailable on the active rendering device; falling back to other hardware or software decoding");
		}
	}
	// settings.output.audio_sample_rate = 48000;

	settings.events.end = [&]() {
		log.verbose("end callback");
		video_finished = true;
	};

	bool result = false;
	if (threaded) {
		std::mutex load_mtx;
		std::condition_variable cv;
		std::optional<AvFileInfo> info_from_thread;
		settings.events.video_frame = [&](const AvVideoFrame &frame) {
			AvFramePtr frame_ptr;
			{
				std::scoped_lock<std::mutex> lock(video_mutex);
				if (!video_frames_thread_to_reuse.empty()) {
					frame_ptr = video_frames_thread_to_reuse.front().frame;
					video_frames_thread_to_reuse.pop_front();
				}
			}
			auto copy = frame.copy(frame_ptr);
			{
				std::scoped_lock lock(video_mutex);
				video_frame_thread = copy;
			}
		};

		settings.events.audio_frame = [&](const AvAudioFrame &frame) {
			auto copy = frame.copy();
			std::scoped_lock lock(audio_mutex);
			audio_frames_thread.push_back(copy);
		};

		// settings.events.file_info = [&](const auto &info) {
		// 	std::unique_lock<std::mutex> lck(mtx);
		// 	info_from_thread = info;
		// };

		thread_keep_running = true;

		std::atomic_bool loading_complete = false;
		thread = std::thread([&]() {
			const auto res = av->load(settings);
			// if (!res) {
			info_from_thread = av->get_file_info();
			cv.notify_all();
			loading_complete = true;
			// }
			if (!res) {
				log.info("av->load() failed");
				return;
			}

			while (thread_keep_running) {
				auto sleep_until = std::chrono::high_resolution_clock::now() + std::chrono::milliseconds(1000 / 120);
				av->process();
				std::this_thread::sleep_until(sleep_until);
			}
		});

		log.verbose("------------- waiting for video info -----------------------");
		{
			auto end_time = std::chrono::high_resolution_clock::now() + std::chrono::seconds(10);
			std::unique_lock lck(load_mtx);
			if (!loading_complete) {
				const auto res = cv.wait_until(lck, end_time);
				if (res == std::cv_status::timeout) {
					log.error("av->load() timeout");
				}
			}
		}
		log.info("-------------- done waiting for video info ---------------------");
		if (info_from_thread) {
			log.verbose("received video info from thread");
			set_file_info(info_from_thread.value());
			result = true;
		} else {
			result = false;
		}
	} else {
		settings.events.video_frame = [this](auto &frame) { on_video_frame(frame); };
		settings.events.audio_frame = [this](auto &frame) { on_audio_frame(frame); };
		// settings.events.file_info = [this](auto &info) { set_file_info(info); };
		result = av->load(settings);
		set_file_info(av->get_file_info());
	}

	if (!result) {
		log.error("Failed to load", path_global.ptr());
		file_info.valid = false;
		set_file_info(file_info);
	}
	return result;
}

void GAVPlayback::set_file_info(const AvFileInfo &info) {
	file_info = info;
	if (!texture) {
		texture = std::make_shared<GAVTexture>(RenderingServer::get_singleton()->get_rendering_device());
	}

	if (!file_info.valid) {
		texture->setup({ AV_PIX_FMT_NONE,
				64,
				64 });
		return;
	}
	texture->log.set_level(log.get_level());
	texture->log.set_name(log.get_name() + String(" - texture"));
	texture->setup(info.video);
	texture->codec_ctx = av->get_video_codec_context();
}

void GAVPlayback::on_video_frame(const AvVideoFrame &frame) const {
	MEASURE;
	// log.info("video");
	if (!texture) {
		log.error("received video frame before texture was created. this should not happen.");
		return;
	}
	texture->update(frame);
}
void GAVPlayback::on_audio_frame(const AvAudioFrame &frame) {
	audio_buffer.resize(frame.byte_size / sizeof(float));
	memcpy(audio_buffer.ptrw(), frame.frame->data[0], frame.byte_size);
	const int channels = frame.frame->ch_layout.nb_channels;
	const int total = frame.frame->nb_samples;
	int sent = 0;
	while (sent < total) {
		// offset indexes the interleaved buffer, so it's in samples, not frames
		const int mixed = mix_audio(total - sent, audio_buffer, sent * channels);
		if (mixed <= 0) {
			log.verbose("audio buffer full, dropped ", total - sent, " frames");
			break;
		}
		sent += mixed;
	}
}

void GAVPlayback::_stop() {
	if (!av)
		return;

	// if (threaded) {
	// 	thread_keep_running = false;
	// 	if (thread.joinable()) {
	// 		thread.join();
	// 	}
	// }
	av->stop();
}
void GAVPlayback::_play() {
	if (!av)
		return;
	keep_processing = true;
	av->play();
}

void GAVPlayback::_set_paused(bool p_paused) {
	if (!av)
		return;
	keep_processing = true;
	av->set_paused(p_paused);
}

bool GAVPlayback::_is_paused() const {
	if (!av)
		return false;
	return av->is_paused();
}

bool GAVPlayback::_is_playing() const {
	// godot video player is a bit weird here imho. is playing should always be true (except on stop), otherwise _update is not being called
	// if (!av)
	// 	return false;
	// return av->is_playing();
	return keep_processing;
}

double GAVPlayback::_get_length() const {
	// if (!av) {
	// 	return 0;
	// }
	// return av->duration_seconds();
	return file_info.duration_millis / 1000.0;
}

double GAVPlayback::_get_playback_position() const {
	if (!av) {
		return 0;
	}
	return av->position_seconds();
}

void GAVPlayback::_seek(double p_time) {
}
void GAVPlayback::_set_audio_track(int32_t p_idx) {
}

Ref<Texture2D> GAVPlayback::_get_texture() const {
	if (Engine::get_singleton()->is_editor_hint()) {
		return thumb_texture;
	}
	if (!texture) {
		log.error("_get_texture called before GAVTexture was created. This should not happen");
		return nullptr;
	}
	return texture->get_texture();
}

int32_t GAVPlayback::_get_channels() const {
	log.info("_get_channels ", file_info.audio.num_channels);
	return file_info.audio.num_channels;
}

int32_t GAVPlayback::_get_mix_rate() const {
	if (!av)
		return 0;
	log.info("_get_mix_rate ", av->sample_rate());
	return av->sample_rate();
}

void GAVPlayback::_update(double p_delta) {
	MEASURE_N("MAIN");
	if (video_finished) {
		callbacks.ended();
		video_finished = false;
		keep_processing = false;
	}

	if (threaded) {
		std::optional<AvVideoFrame> frame;
		{
			std::scoped_lock lock(video_mutex);
			if (video_frame_thread) {
				frame = video_frame_thread.value();
				video_frame_thread.reset();
			}
		}
		if (frame) {
			on_video_frame(frame.value());
			{
				std::scoped_lock lock(video_mutex);
				video_frames_thread_to_reuse.push_back(frame.value());
			}
		}
		{
			// TODO: audio
			std::deque<AvAudioFrame> audio_frames;
			{
				std::scoped_lock lock(audio_mutex);
				if (!audio_frames_thread.empty()) {
					audio_frames.insert(audio_frames.end(), audio_frames_thread.begin(), audio_frames_thread.end());
				}
				audio_frames_thread.clear();
			}
			if (!audio_frames.empty()) {
				for (const auto &f : audio_frames) {
					on_audio_frame(f);
				}
			}
		}
	} else {
		if (!av) {
			return;
		}
		av->process();
	}
}
