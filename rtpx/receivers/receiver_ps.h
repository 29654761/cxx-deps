/**
 * @file receiver_ps.h
 * @brief
 * @author Shijie Zhou
 * @copyright 2024 Shijie Zhou
 */

#pragma once

#include "receiver.h"


namespace rtpx
{

	class receiver_ps :public receiver
	{
	public:
		receiver_ps(asio::io_context& ioc, int32_t ssrc, media_type_t mt, const sdp_format& fmt, spdlogger_ptr log);
		virtual ~receiver_ps();

		virtual bool insert_packet(packet_ptr pkt);
	private:
		bool find_a_frame(std::vector<packet_ptr>& pkts);
		void check_for_drop();
		void combin_frame(const std::vector<packet_ptr>& pkts);

		// 视频编码，取自 PSM 里视频流的 stream_type（0x1B=H264、0x24=H265）；没收到 PSM 前按 H264
		codec_type_t video_codec_ = codec_type_h264;

	};


}