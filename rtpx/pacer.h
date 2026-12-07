/**
 * @file pacer.h
 * @brief 视频发送平滑（pacing）
 */

#pragma once

#include "packet.h"
#include "rtpx_def.h"
#include <asio.hpp>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

namespace rtpx
{
	/**
	 * 视频 RTP 发送平滑器，结构参考 libwebrtc 的 PacingController（按速率发、积压多了提速、音频与重传不排队）：
	 *
	 * 编码器一次交出一整帧，拆包后若立即全部发出，一个 I 帧（上百个包）会在 1ms 内突发出去，
	 * 路径上任何缓冲小的环节（云出口限速、运营商队列、对端网关接收缓冲）都会成片丢包，
	 * 对端拿不到完整关键帧就反复要关键帧，画面持续花屏。
	 *
	 * 因此拆好的包先进队列，由定时器按发送速率匀速发出。发送速率取以下两者的较大值：
	 *   1. 近 1 秒实际视频码率 × PACING_FACTOR（2.5）：平时 P 帧几乎不排队。
	 *      libwebrtc 用的是带宽估计值 × 1.1（开 transport-cc 时），网关没有带宽估计，改按实测码率留足余量；
	 *   2. 让队首包在 MAX_QUEUE_TIME（30ms）内发出所需的速率：每一帧（含 I 帧）最晚 30ms 内发完，
	 *      即按一帧的时长摊开发送（25fps 帧间隔 40ms），帧率再高也不会一帧压一帧地积压。
	 *      libwebrtc 这里是 2 秒，因为它有带宽估计能让编码器降码率、限制关键帧大小；网关没有这个闭环，只能靠时限控制延迟。
	 *
	 * 只给视频媒体包用；音频不经过这里，NACK/RTX 重传也直接发（libwebrtc 中重传优先级最高）。
	 */
	class pacer :public std::enable_shared_from_this<pacer>
	{
	public:
		typedef std::function<void(packet_ptr)> send_handler;

		pacer(asio::io_context& ioc, send_handler send);
		~pacer();

		// 包进队列；队列空且预算充足时当场发出，否则等定时器发
		void enqueue(packet_ptr pkt);
		// 停止定时器并丢弃未发出的包，媒体流关闭时调用
		void stop();

	private:
		typedef std::chrono::steady_clock clock;

		// 队列里的包及其入队时刻（用于计算队首等待时长）
		struct queued_packet
		{
			packet_ptr pkt;
			clock::time_point enqueued_at;
		};

		// 码率统计窗口里的一条记录：某时刻入队了多少字节
		struct rate_sample
		{
			clock::time_point at;
			size_t bytes;
		};

		void process_locked(clock::time_point now);
		double pacing_rate_bps_locked(clock::time_point now);
		void schedule_locked();
		void on_timer(const std::error_code& ec);

	private:
		static constexpr double PACING_FACTOR = 2.5;                        // 发送速率相对平均码率的倍数
		static constexpr std::chrono::milliseconds MAX_QUEUE_TIME{ 30 };    // 包在队列里最多等待的时长，即一帧最晚多久发完
		static constexpr std::chrono::milliseconds PROCESS_INTERVAL{ 5 };   // 定时器发送节拍
		static constexpr std::chrono::milliseconds RATE_WINDOW{ 1000 };     // 平均码率统计窗口
		static constexpr double MIN_RATE_BPS = 300 * 1000;                  // 发送速率下限，防止码率统计为 0 时停发

		std::mutex mutex_;
		asio::steady_timer timer_;
		send_handler send_;

		std::deque<queued_packet> queue_;   // 待发包，FIFO
		size_t queue_bytes_ = 0;            // 队列里包的总字节数
		std::deque<rate_sample> samples_;   // RATE_WINDOW 内的入队记录
		size_t window_bytes_ = 0;           // samples_ 的字节总和

		// 发送预算（字节），按速率随时间累积，每发一个包扣除其大小；允许为负（欠账），欠账期间不再发
		double budget_bytes_ = 0;
		clock::time_point last_process_;    // 上次累积预算的时刻
		bool timer_armed_ = false;          // 定时器是否已在等待
		bool stopped_ = false;
	};

	typedef std::shared_ptr<pacer> pacer_ptr;
}
