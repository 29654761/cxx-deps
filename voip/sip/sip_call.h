#pragma once
#include "../call.h"
#include <sip/sip_connection.h>
#include "bfcp.h"

namespace voip
{
	namespace sip
	{
		class endpoint;
		typedef std::shared_ptr<endpoint> endpoint_ptr;

		class sip_call:public call
		{
		public:
			friend endpoint;
			// stun：透传给 rtpx::rtp_session 的 STUN 开关（见 call 构造说明）
			sip_call(endpoint_ptr ep,sip_connection_ptr con, const std::string& local_alias, const std::string& remote_alias, direction_t direction,
				const std::string& nat_address, int port, rtpx::port_range_ptr rtp_ports, bool stun = true);
			~sip_call();

			bool set_invite(const sip_message& invite);

			virtual std::string id()const;
			virtual bool start(bool audio, bool video, bool use_rtp_address);
			virtual void stop(voip::call::reason_code_t reason);
			virtual bool require_keyframe();
			virtual bool require_keyframe(const std::string& mid);
			virtual bool answer();
			virtual bool refuse();
			virtual bool request_presentation_role();
			virtual void release_presentation_role();
			virtual bool has_presentation_role();
			virtual bool cancel_presentation_request();
			virtual bool has_presentation_capability();
			virtual bool revoke_presentation_role();
			virtual bool remote_addr(std::string& ip, int& port);

			std::string con_id()const;

			void on_re_invite(const sip_message& msg);
			void on_trying(const sip_message& msg);
			void on_ringing(const sip_message& msg);
			void on_ack(const sip_message& msg);
			void on_info(const sip_message& msg);
			void on_bye(const sip_message& msg);
			void on_cancel(const sip_message& msg);
			void on_decline(const sip_message& msg);
			// INVITE 收到 3xx-6xx 终极响应：记下状态码与状态行（见 call::final_response_t）
			void set_invite_final_response(const sip_message& msg);
			void on_options(const sip_message& msg);
			void on_response(const sip_message& msg);
			void on_update(const sip_message& msg);

			void make_call_id();

			void set_gkclient(bool isgk) { is_gk_client_ = isgk; }

			void set_video_mid(const std::string& mid) { video_mid_ = mid; }
			void set_audio_mid(const std::string& mid) { audio_mid_ = mid; }

			// 辅流（BFCP）支持开关。开启后主叫 offer 携带第二条 video（mid=extend_video）与
			// m=application UDP/BFCP；被叫按对端 offer 自适应。须在 start() 之前设置
			void set_content_support(bool support) { content_support_ = support; }


			sip_connection_ptr get_con()const;


		private:
			// 从全局能力集（rtpx::media_capabilities::global()）创建媒体流并生成 send 格式，
			// offer 的 rtpmap 即能力集内容；应答方向的格式交集过滤由 rtpx 在 set_remote_sdp 内完成
			bool add_audio_channel();
			bool add_video_channel();
			// 辅流视频流（mid=extend_video），格式取自能力集，带 a=content:slides 与
			// a=label:<mstrm>（RFC 4796/4574）；同时生成配套的 BFCP application 行声明
			// （m=application UDP/BFCP，a=floorid:2 mstrm:<label>），主叫 offer 时插入。
			// BFCP 授予后由 call::send_video_frame(is_extend=true) 发送辅流
			bool add_extend_video_channel();
		private:
			// 生成发给对端的 SDP 收尾处理：剥离 UDP 前缀、填充本端地址端口、补充带宽与方向信息
			void postprocess_local_sdp(rtpx::sdp& sdp);
		private:
			bool invite();
			bool invite_rsp(const sip_message& invite, const std::string& sdp);
			bool bye();
			// 发 CANCEL 撤销本端未接通的 INVITE（RFC 3261 §9）：与 INVITE 同 Request-URI/
			// Call-ID/From/To/CSeq 序号，顶层 Via（branch）逐字节一致
			bool cancel();
			bool trying(const sip_message& invite);
			bool ringing(const sip_message& invite);
			bool ack(const sip_message& msg);
			bool options();
			// 发对话内 INFO 请求（目前用于按键）
			bool info(const std::string& content_type, const std::string& body);
		public:
			// 按键：对端协商了 telephone-event 走 RFC 4733，否则 SIP INFO（application/dtmf-relay）
			virtual dtmf_method_t dtmf_method();
		protected:
			virtual bool send_dtmf_signaling(char digit, int duration_ms);
		private:
			void make_contact(sip_address& contact);
			// 对话内后续请求（ACK/BYE/OPTIONS）的 Request-Line 目标（RFC 3261 远程目标）：
			// 优先用对端 Contact 地址（穿透代理场景下，代理不会转发以代理地址为目标的请求），
			// 对话尚未建立时回落到原请求 URI
			voip_uri remote_target_uri()const;
			uint32_t get_cseq();
			// 对端 183（Session Progress）处理：应用早媒体 SDP 并通知呼叫进行中
			void on_progress(const sip_message& msg);
			void handle_timer(call_ptr call,const std::error_code& ec);
			// stop() 的延迟收尾（关连接/清引用/销毁回调）：给挂断信令的异步写出与对端应答留窗口
			void handle_stop_teardown(call_ptr call, sip_connection_ptr con, voip::call::reason_code_t reason, const std::error_code& ec);
			void handle_sipcon_close(call_ptr call, sip_connection_ptr con);

			void set_con(sip_connection_ptr con);
			void clear_con();

			uint16_t make_bfcp_transaction_id();
		private:
			// ---------- BFCP 辅流（对应 h323_call 的 H.239） ----------
			// 绑定本地 BFCP 端口并初始化默认参数（主叫 offer 前调用）
			bool bind_bfcp_socket();
			// 从对端 offer/answer 的 BFCP 行取服务端地址与 confid/userid/floorid，完成协商
			bool start_bfcp(const rtpx::sdp& remote_sdp);
			void stop_bfcp();
			void handle_bfcp_message(const bfcp::message& msg, const asio::ip::udp::endpoint& ep);
			// 在 SDP 中查找 BFCP application 行
			const rtpx::sdp_media* find_bfcp_media(const rtpx::sdp& sdp)const;
			// offer/answer 中提取 BFCP 行的属性（a=confid/userid/floorid/floorctrl）
			void parse_bfcp_attributes(const rtpx::sdp_media& m);
			// 统一的辅流令牌状态回调出口（对齐 h323 的 on_h239_presentation_role_changed）
			void on_bfcp_presentation_role_changed(bool owned, bool active);
			// 丢弃挂起的对端 FloorRequest（对端撤回、通话结束），返回是否确有挂起
			bool clear_bfcp_pending_request();
			// 已撤销申请迟到的 FloorRequestStatus：认出来就处理掉（授予/排队中的立即 FloorRelease），返回 true 表示已处理
			bool handle_cancelled_floor_request_status(const bfcp::message& msg, uint8_t status);
		protected:
			// 上层对挂起的 FloorRequest 做出决定（io 线程）：发 FloorRequestStatus(Granted/Denied) 通知
			virtual void handle_presentation_response(uint64_t request_id, bool accept);
		private:
		private:
			std::atomic<bool> active_;
			bool is_gk_client_ = false;
			endpoint_ptr ep_;
			asio::steady_timer timer_;
			// stop() 专用收尾定时器：与 1 秒心跳 timer_ 分开，避免收尾等待被心跳重挂取消
			asio::steady_timer stop_timer_;

			mutable std::mutex con_mutex_;
			sip_connection_ptr con_tmp_;
			sip_connection_ptr con_;

			std::atomic<uint32_t> cseq_base_;
			std::string call_id_;
			std::string my_tag_;
			std::string other_tag_;
			std::vector<std::string> record_route_;

			// 对端 Contact 地址（RFC 3261 远程目标）：入呼叫取 INVITE 的 Contact，
			// 出呼叫随对端 180/183/200 响应的 Contact 刷新，供后续 ACK/BYE/OPTIONS 组 Request-Line
			voip_uri remote_target_;

			sip_message invite_;

			// 我方发出 INVITE 时的关键参数：CANCEL 必须与之逐字节一致（RFC 3261 §9.1）
			std::string invite_branch_;
			uint32_t invite_cseq_ = 0;
			sip_address invite_to_;

			bool invite_pending_ = false;		// 我方 INVITE 事务未决（已发出、未收到终极响应）
			bool answered_ = false;				// 被叫已对 INVITE 回 200 OK（区分接通 ACK 与 487/603 的 ACK）
			bool got_ack = false;
			bool got_bye = false;
			// 未接通挂断时 INVITE 事务的终极响应已收/发（CANCEL 的 200 或 INVITE 的 487），用于停止重试、避免重复回终极响应
			bool got_invite_final_rsp = false;

			int heartbeat_ = 0;
			int keyframe_ = 3;

			std::atomic<uint16_t> bfcp_transaction_id_;

			std::string video_mid_;
			std::string audio_mid_;

			// ---------- BFCP 辅流状态（对齐 h323 的 h239 状态） ----------
			bool content_support_ = false;
			std::shared_ptr<bfcp_client> bfcp_;
			bool bfcp_negotiated_ = false;              // SDP 中 BFCP 协商成功
			bool bfcp_owned_ = false;                   // 持有辅流令牌（h239_token_owned_）
			bool bfcp_pending_ = false;                 // 我方请求进行中
			bool bfcp_remote_owned_ = false;            // 对端持有（我方作为 chair 授予）
			uint32_t bfcp_conference_id_ = 0;
			uint16_t bfcp_user_id_ = 0;
			uint16_t bfcp_remote_user_id_ = 0;
			uint16_t bfcp_floor_id_ = 0;
			uint16_t bfcp_mstrm_ = 12;                  // 媒体流编号，与 extend_video 行的 a=label 对应（RFC 4583）
			rtpx::sdp_media bfcp_media_;                // 主叫 offer 的 BFCP application 行声明（add_extend_video_channel 生成）
			uint16_t bfcp_floor_request_id_ = 0;        // 我方请求的 Floor Request ID（对端分配）
			uint16_t bfcp_remote_floor_request_id_ = 0; // 对端请求的 Floor Request ID（我方分配）
			bool bfcp_remote_granted_by_us_ = false;    // 对端令牌是我方作为主席授予的（只有这种我方才能收回）。
			                                            // 随 bfcp_remote_owned_ 一起清零，所以对端主席路径（FloorStatus/通知）置位时它恒为 false
			// 我方撤销过（cancel_presentation_request）、对端还可能迟到应答的申请，用来认出迟到的 FloorRequestStatus：
			// 授予就立即 FloorRelease 交还，拒绝/已释放就忘掉它；都不回调上层
			bool bfcp_cancelled_ = false;
			uint16_t bfcp_cancelled_transaction_ = 0;       // 被撤销申请的 FloorRequest 事务号
			uint16_t bfcp_cancelled_floor_request_id_ = 0;  // 被撤销申请的 Floor Request ID（非 0 表示已对它发过 FloorRelease）

			// 挂起的对端 FloorRequest：已回 Pending、交给上层（on_presentation_request）决定、尚未给出最终结果。
			// 受 presentation_mutex_ 保护
			struct bfcp_pending_request_t
			{
				uint64_t id = 0;                 // 申请标识，0 表示没有挂起的申请
				uint16_t transaction_id = 0;     // 对端 FloorRequest 的事务号（识别 UDP 重传）
				uint16_t user_id = 0;            // 申请方 user id
				uint16_t floor_id = 0;           // 申请的 floor
				uint16_t floor_request_id = 0;   // 我方为这次申请分配的 Floor Request ID
			} bfcp_pending_req_;
			uint16_t bfcp_pending_transaction_ = 0;
			uint16_t bfcp_local_port_ = 0;


		};


	}
}
