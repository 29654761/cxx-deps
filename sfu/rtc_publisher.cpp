#include "rtc_publisher.h"
#include <string.h>
#include <cmath>

// rtc_set_audio_level 是 librtc 0.5.2 接口；旧 SDK（如 Windows 本地 E:/cxx-build/srtc）头文件无此声明、
// 库无此导出，直接调用编译/链接都过不了。SDK 升到 0.5.2+ 后定义 RTC_HAS_SET_AUDIO_LEVEL=1 即启用，
// 默认关闭（做法同 rtc_client.cpp 的 RTC_HAS_SET_DEVICE_TYPE）
#ifndef RTC_HAS_SET_AUDIO_LEVEL
#define RTC_HAS_SET_AUDIO_LEVEL 0
#endif

rtc_publisher::rtc_publisher()
{
	memset(&options_, 0, sizeof(options_));
}

rtc_publisher::~rtc_publisher()
{
	// 销毁本地轨道会等在途的关键帧回调返回（rtc-go rtc_destroy_local_track），
	// 保证析构后不会再以 this 为 context 回调
	close();
}

bool rtc_publisher::open(int codec)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (handle_)
		return false;


	handle_ = rtc_create_local_track(codec);
	if (!handle_)
		return false;

	return true;
}

void rtc_publisher::close()
{
	void* h = nullptr;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (handle_)
		{
			h = handle_;
			handle_ = nullptr;
		}
	}

	if (h)
	{
		rtc_destroy_local_track(h);
	}
}

bool rtc_publisher::publish(void* channel_handler, const rtc_publish_options_t& options)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (channel_handler_||!channel_handler)
		return false;

	channel_handler_ = channel_handler;
	options_ = options;
	register_keyframe_callback();
	int r=rtc_publish_local_track(channel_handler_, handle_, &options_);
	if(r!=RTC_OK)
	{
		channel_handler_ = nullptr;
		return false;
	}
	return true;
}

bool rtc_publisher::publish_mcu(void* channel_handler, const rtc_publish_options_t& options,int kind)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (channel_handler_ || !channel_handler)
		return false;

	channel_handler_ = channel_handler;
	options_ = options;
	// desc 为空时按 kind 给默认值（原先不分 kind 一律写 mcu_video，音频合成流的 desc 也成了 mcu_video）
	if (options_.desc[0] == '\0')
	{
		const char* def = (kind == 0) ? "mcu_audio" : "mcu_video";
		strncpy(options_.desc, def, sizeof(options_.desc) - 1);
	}
	// 必须在发布前注册：rtc-go 的发布会改写轨道 id 并开始读 RTCP
	register_keyframe_callback();
	if (kind == 0)
	{
		int r = rtc_publish_mcu_audio_track(channel_handler_, handle_, &options_);
		if (r != RTC_OK)
		{
			channel_handler_ = nullptr;
			return false;
		}
		return true;
	}
	else if (kind == 1)
	{
		int r = rtc_publish_mcu_video_track(channel_handler_, handle_, &options_);
		if (r != RTC_OK)
		{
			channel_handler_ = nullptr;
			return false;
		}
		return true;
	}
	else
	{
		return false;
	}
}

void rtc_publisher::set_keyframe_request_callback(keyframe_request_handler handler)
{
	std::lock_guard<std::mutex> lock(keyframe_mutex_);
	keyframe_handler_ = std::move(handler);
}

void rtc_publisher::register_keyframe_callback()
{
	if (!handle_)
		return;

	bool has_handler = false;
	{
		std::lock_guard<std::mutex> lock(keyframe_mutex_);
		has_handler = (bool)keyframe_handler_;
	}
	if (has_handler)
	{
		rtc_set_keyframe_request_callback(handle_, s_rtc_keyframe_request_callback, this);
	}
}

void rtc_publisher::s_rtc_keyframe_request_callback(void* context, const char* track_id)
{
	rtc_publisher* p = (rtc_publisher*)context;
	keyframe_request_handler handler;
	{
		std::lock_guard<std::mutex> lock(p->keyframe_mutex_);
		handler = p->keyframe_handler_;
	}
	if (handler)
	{
		handler(track_id ? track_id : "");
	}
}

void rtc_publisher::unpublish()
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (channel_handler_)
	{
		rtc_unpublish_local_track(channel_handler_, handle_);
		channel_handler_ = nullptr;
	}
}

bool rtc_publisher::write_sample(uint8_t* data, int length, uint32_t samples)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if(!handle_)
		return false;

	int r = rtc_write_sample(handle_, data, length, samples);
	if (r != RTC_OK)
		return false;
	return true;
}

bool rtc_publisher::write_sample_ts(uint8_t* data, int length, int64_t capture_time_us)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if(!handle_)
		return false;

	int r = rtc_write_sample_ts(handle_, data, length, capture_time_us);
	if (r != RTC_OK)
		return false;
	return true;
}

bool rtc_publisher::set_audio_level(int level, bool voice)
{
#if RTC_HAS_SET_AUDIO_LEVEL
	std::lock_guard<std::mutex> lock(mutex_);
	if (!handle_)
		return false;

	return rtc_set_audio_level(handle_, level, voice ? 1 : 0) == RTC_OK;
#else
	(void)level;
	(void)voice;
	return false;
#endif
}

int rtc_publisher::pcm_audio_level(const int16_t* pcm, int samples)
{
	if (!pcm || samples <= 0)
		return 127;

	double sum = 0;
	for (int i = 0; i < samples; i++)
	{
		double v = pcm[i];
		sum += v * v;
	}
	double rms = std::sqrt(sum / samples);
	if (rms < 1.0)
		return 127;

	// dBov = 20·log10(rms/32768) ≤ 0，audio-level 取其相反数并截断到 0~127
	double level = -20.0 * std::log10(rms / 32768.0);
	if (level < 0)
		level = 0;
	if (level > 127)
		level = 127;
	return (int)std::lround(level);
}
