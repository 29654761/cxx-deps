/**
 * @file pacer.cpp
 * @brief 视频发送平滑（pacing），设计说明见 pacer.h
 */

#include "pacer.h"
#include <algorithm>

namespace rtpx
{
	pacer::pacer(asio::io_context& ioc, send_handler send)
		:timer_(ioc)
		,send_(std::move(send))
		,last_process_(clock::now())
	{
	}

	pacer::~pacer()
	{
	}

	void pacer::enqueue(packet_ptr pkt)
	{
		std::lock_guard<std::mutex> lk(mutex_);
		if (stopped_)
			return;

		auto now = clock::now();
		size_t bytes = pkt->size();
		queue_.push_back({ pkt, now });
		queue_bytes_ += bytes;
		samples_.push_back({ now, bytes });
		window_bytes_ += bytes;

		process_locked(now);
		if (!queue_.empty())
		{
			schedule_locked();
		}
	}

	void pacer::stop()
	{
		std::lock_guard<std::mutex> lk(mutex_);
		stopped_ = true;
		queue_.clear();
		queue_bytes_ = 0;
		std::error_code ec;
		timer_.cancel(ec);
	}

	void pacer::process_locked(clock::time_point now)
	{
		double rate_bps = pacing_rate_bps_locked(now);
		double elapsed_s = std::chrono::duration<double>(now - last_process_).count();
		last_process_ = now;

		// 预算按速率累积，但不能因空闲攒太多（否则空闲后又是一次突发）：
		// 上限为一个发送节拍的量，且至少够发一个整包，保证空闲后的第一个包能立即发出
		double max_budget = std::max(rate_bps / 8 * std::chrono::duration<double>(PROCESS_INTERVAL).count(),
			(double)(MAX_RTP_PAYLOAD_SIZE + 100));
		budget_bytes_ = std::min(budget_bytes_ + rate_bps / 8 * elapsed_s, max_budget);

		while (!queue_.empty() && budget_bytes_ > 0)
		{
			auto item = std::move(queue_.front());
			queue_.pop_front();
			size_t bytes = item.pkt->size();
			queue_bytes_ -= bytes;
			budget_bytes_ -= (double)bytes;
			send_(item.pkt);
		}
	}

	double pacer::pacing_rate_bps_locked(clock::time_point now)
	{
		// 滑出统计窗口的记录
		while (!samples_.empty() && now - samples_.front().at > RATE_WINDOW)
		{
			window_bytes_ -= samples_.front().bytes;
			samples_.pop_front();
		}

		double window_s = std::chrono::duration<double>(RATE_WINDOW).count();
		double rate_bps = (double)window_bytes_ * 8 / window_s * PACING_FACTOR;

		// 队首包必须在 MAX_QUEUE_TIME 内发出：按剩余时间算出清空队列所需的速率
		if (!queue_.empty())
		{
			auto waited = now - queue_.front().enqueued_at;
			double remain_s = std::chrono::duration<double>(MAX_QUEUE_TIME - waited).count();
			remain_s = std::max(remain_s, 0.001);
			rate_bps = std::max(rate_bps, (double)queue_bytes_ * 8 / remain_s);
		}

		return std::max(rate_bps, MIN_RATE_BPS);
	}

	void pacer::schedule_locked()
	{
		if (timer_armed_)
			return;

		timer_armed_ = true;
		timer_.expires_after(PROCESS_INTERVAL);
		timer_.async_wait(std::bind(&pacer::on_timer, shared_from_this(), std::placeholders::_1));
	}

	void pacer::on_timer(const std::error_code& ec)
	{
		std::lock_guard<std::mutex> lk(mutex_);
		timer_armed_ = false;
		if (ec || stopped_)
			return;

		process_locked(clock::now());
		if (!queue_.empty())
		{
			schedule_locked();
		}
	}
}
