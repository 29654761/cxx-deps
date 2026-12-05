#pragma once
#include "../call.h"
#include "gk_client.h"
#include <sys2/ring_buffer.hpp>
#include <sys2/asio_queue.hpp>
#include <ptlib.h>
#include <opal.h>
#include <ptlib/ipsock.h>
#include <h323/h323pdu.h>
#include <h323/h235dh.h>
#include <atomic>
#include <asio.hpp>


namespace voip
{
	namespace h323
	{
		typedef std::shared_ptr<endpoint> endpoint_ptr;

		class h323_call:public call
		{
		public:
			friend endpoint;
			enum master_slave_status_t
			{
				indeterminate,
				master,
				slave,
			};
			enum media_channel_type_t
			{
				notmal,
				extend,
				h239_control,
			};
			struct media_channel_t
			{
				int channel_number = -1;
				int session_id = -1;
				int payload_type = 0;
				media_channel_type_t type = notmal;
				
				int max_bitrate = 19200;	// H.245 maxBitRate，单位 100bit/s（19200 = 1920kbps）
				std::string mid;
				media_type_t media_type = media_type_t::media_type_unknown;
				codec_type_t codec_type = codec_type_t::codec_type_unknown;
				int frequency = 0;
				uint8_t profile = 0x40;
				uint16_t level = 0x005c;
				uint32_t mbps = 540;
				uint32_t mfs = 34;
				uint32_t max_nal_size = 1400;
			};

			typedef std::shared_ptr<asio::ip::tcp::socket> tcp_socket_ptr;
			typedef std::function<void(call_ptr, const PGloballyUniqueID&, const PGloballyUniqueID&)> on_facility_t;


			// stun：透传给 rtpx::rtp_session 的 STUN 开关（见 call 构造说明）
			h323_call(endpoint_ptr ep, tcp_socket_ptr h225_skt, const std::string& local_alias, const std::string& remote_alias, direction_t direction,
				const std::string& nat_address, int port,
				rtpx::port_range_ptr h245_ports, rtpx::port_range_ptr rtp_ports, bool stun = true);

			h323_call(endpoint_ptr ep,const asio::ip::tcp::endpoint& h225_addr, const std::string& local_alias, const std::string& remote_alias, direction_t direction,
				const std::string& nat_address, int port,
				rtpx::port_range_ptr h245_ports, rtpx::port_range_ptr rtp_ports, bool stun = true);

			~h323_call();

			void set_gk_client(std::shared_ptr<gk_client> gkclient) { gkclient_ = gkclient; }

			// 辅流（H.239）支持开关：开启后视频呼叫在 TCS 能力集中附加 extend_video 通道与
			// h239 控制通道（与 sip 侧 BFCP 的 set_content_support 对应）。须在 start() 之前设置
			void set_content_support(bool support) { content_support_ = support; }
			bool content_support()const { return content_support_; }
			// 视频码率上限（kbps，0=默认 1920），作用于主视频与辅流通道的 maxBitRate。须在 start() 之前设置
			void set_video_max_bitrate(int kbps) { video_max_bitrate_ = kbps; }

			virtual std::string id()const;
			virtual bool start(bool audio, bool video, bool use_rtp_address);
			virtual void stop(voip::call::reason_code_t reason);
			virtual bool require_keyframe();
			virtual bool answer();
			virtual bool refuse();
			virtual bool request_presentation_role();
			virtual void release_presentation_role();
			virtual bool has_presentation_role();
			virtual bool cancel_presentation_request();
			virtual bool has_presentation_capability();
			virtual bool revoke_presentation_role();
			virtual bool remote_addr(std::string& ip, int& port);

			void setup(const voip_uri& url,const std::string& call_id="", const std::string& conf_id="",int call_ref=-1);
			void facility(const voip_uri& url, const PGloballyUniqueID& call_id, const PGloballyUniqueID& conf_id);


			void set_on_facility_event(on_facility_t handler) { on_facility_event = handler; }
		private:
			bool start_h245_listen();
			bool start_h245_connect(const std::string& h245_addr,int h245_port);

			// H.245 通道是否可用：已有 H.245 TCP 连接，或已协商为隧道
			bool h245_ready()const { return h245_skt_ != nullptr || h245_tunnel_active_; }
			// 发送一条已 PER 编码的 H.245 消息：隧道模式装进 H.225 Facility 的 h245Control，否则加 TPKT 头走 H.245 连接
			bool send_h245(const PBYTEArray& pdu);
			// 启用 H.245 隧道：之后 H.245 全部经 H.225 信令连接收发，并开始能力交换
			void start_h245_tunnel();
			// H.225 消息里的隧道协商结果与隧道承载的 H.245 消息
			void update_h245_tunneling(const H225_H323_UU_PDU& pdu, Q931::MsgTypes msg_type);
			void handle_tunneled_h245(const H225_H323_UU_PDU& pdu);
			// 对端通告的 H.245 地址从我方能否连到：私网地址且与信令连接的来源 IP 不同，视为连不到
			bool is_h245_address_reachable(const PIPSocket::Address& addr);
			// 处理对端通告的 H.245 地址（Connect / Facility startH245）：能连就主动连；穿越模式下连不到就等终端连进来
			void connect_remote_h245(const PIPSocket::Address& addr, WORD port);

			bool find_compatible_channel(const media_channel_t& chann, media_channel_t& cmp);

			void start_open_local_chnnnels();
			void close_remote_channels();
			void close_local_channels();


			void set_media_crypto_suites();

			// 本端音频能力：G.711A 与 G.711U，A-law 在前、协商时优先
			void add_audio_channel_g711();
			// 回调一次 on_hangup：同一通呼叫可能从多条路径得知结束（ReleaseComplete、EndSession、TCP 断开），只通知上层一次
			void notify_hangup(call::reason_code_t reason);
			void add_video_channel_h264();
			void add_extend_video_channel_h264();

			bool get_local_channel(int chann_num, media_channel_t& chann);
			bool get_remote_channel(int chann_num, media_channel_t& chann);

			rtpx::media_stream_ptr get_media_stream(media_type_t mt,const std::string& mid);
			bool remove_media_stream(const std::string& mid);

			// sockaddr_storage 转 asio udp endpoint（H.245 通告的对端媒体地址）
			static asio::ip::udp::endpoint sockaddr_to_endpoint(const sockaddr_storage& addr);

			bool has_h239_control();
			bool find_extend_video(media_channel_t& remote,media_channel_t& local);
			unsigned get_local_terminal_label()const { return mcu_number_ * 256 + terminal_number_; }
		private:
			//h225
			bool send_setup(const voip_uri& url);
			bool send_facility(H225_FacilityReason::Choices reason,bool from_dest,bool heartbeat=false);
			bool send_call_proceeding();
			bool send_alerting();
			bool send_connect();
			bool send_release_complete(H225_ReleaseCompleteReason::Choices reason,bool from_dest);
			bool send_empty();
			bool send_status(const H225_GloballyUniqueID& uuid);

			//h245
			bool send_terminal_capability_set();
			bool send_terminal_capability_set_ack(uint32_t seq);
			bool send_terminal_capability_set_reject(uint32_t seq, H245_TerminalCapabilitySetReject_cause::Choices cause);
			bool send_master_slave_determination();
			bool send_master_slave_determination_ack(bool is_master);
			bool send_master_slave_determination_reject();

			bool send_generic_indication();
			bool send_miscellaneous_indication(int logical_channel);
			bool send_miscellaneous_command(int logical_channel); // this for require key frame
			bool send_flow_control_indication();
			// H.245 UserInputIndication 发一个按键：对端能力集声明了 dtmf 用 signal（带时长），否则用 alphanumeric
			bool send_user_input_indication(char digit, int duration_ms);
		public:
			// 对端能力集声明了任意 UserInput 能力 → H.245 UserInputIndication；一项都没声明（如小鱼易连）
			// 说明它不收信令按键，只听音频里的双音 → inband。不走 RTP telephone-event（H.323 很少协商它）
			virtual dtmf_method_t dtmf_method() { return remote_ui_any_ ? dtmf_method_t::signaling : dtmf_method_t::inband; }
		protected:
			virtual bool send_dtmf_signaling(char digit, int duration_ms) { return send_user_input_indication(digit, duration_ms); }
		private:

			bool send_request_channel_close(int logical_channel, H245_RequestChannelClose_reason::Choices reason);
			bool send_request_channel_close_ack(int logical_channel);
			bool send_request_channel_close_reject(int logical_channel, H245_RequestChannelCloseReject_cause::Choices cause);

			bool send_open_audio_logical_channel(int logical_channel, H245_AudioCapability::Choices codec,int session_id,
				int payload_type,const PIPSocket::Address& local_media_ctrl_address, WORD local_media_ctrl_port);
			bool send_open_video_logical_channel(int logical_channel, H245_VideoCapability::Choices codec, int session_id, int max_bitrate,
				int payload_type,const PIPSocket::Address& local_media_ctrl_address, WORD local_media_ctrl_port, const H245_ArrayOf_GenericParameter& collapsing);

			
			bool send_open_logical_channel_ack(int logical_channel, int session_id,
				const PString& media_addr,WORD media_port,
				const PString& media_ctrl_addr, WORD media_ctrl_port);
			bool send_open_logical_channel_reject(int logical_channel, H245_OpenLogicalChannelReject_cause::Choices cause);

			bool send_close_logical_channel(int logical_channel, H245_CloseLogicalChannel_reason::Choices reason);
			bool send_close_logical_channel_ack(int logical_channel);

			bool send_end_session_command();

			bool send_round_trip_delay_request();
			bool send_round_trip_delay_response(uint32_t seq);

			bool send_h239_flow_control_release_request(unsigned logical_channel, unsigned bit_rate);
			bool send_h239_flow_control_release_response(unsigned logical_channel, bool acknowledge);
			bool send_h239_presentation_request(unsigned logical_channel,unsigned symmetry_breaking,unsigned terminal_label);
			bool send_h239_presentation_response(unsigned logical_channel,bool acknowledge, unsigned terminal_label);
			bool send_h239_presentation_release(unsigned logical_channel,unsigned terminal_label);
			bool send_h239_presentation_owner(unsigned logical_channel, unsigned terminal_label);
		private:
			void fill_capability(H245_ArrayOf_CapabilityTableEntry& entries, H245_ArrayOf_CapabilityDescriptor& descs);

			void on_h225_tpkt(const PBYTEArray& tpkt);
			void on_h245_tpkt(const PBYTEArray& tpkt);

			void on_setup(const H225_Setup_UUIE& uuie,const Q931& q931);
			void on_call_proceeding(const H225_CallProceeding_UUIE& uuie);
			void on_status_inquiry(const H225_StatusInquiry_UUIE& uuie);
			void on_alerting(const H225_Alerting_UUIE& uuie);
			void on_facility(const H225_H323_UU_PDU& pdu, const Q931& q931);
			void on_connect(const H225_Connect_UUIE& uuie, const Q931& q931);
			void on_release_complete(const H225_ReleaseComplete_UUIE& uuie);

			void on_terminal_capability_set(const H245_TerminalCapabilitySet& body);
			void on_terminal_capability_set_ack(const H245_TerminalCapabilitySetAck& body);
			void on_terminal_capability_set_reject(const H245_TerminalCapabilitySetReject& body);

			void on_master_slave_determination(const H245_MasterSlaveDetermination& body);
			void on_master_slave_determination_ack(const H245_MasterSlaveDeterminationAck& body);
			void on_master_slave_determination_reject(const H245_MasterSlaveDeterminationReject& body);

			void on_terminal_capability_complete();
			void on_master_slave_determination_complete(master_slave_status_t my_role);

			void on_open_logical_channel(const H245_OpenLogicalChannel& body);
			void on_open_logical_channel_ack(const H245_OpenLogicalChannelAck& body);
			void on_open_logical_channel_reject(const H245_OpenLogicalChannelReject& body);
			void on_close_logical_channel(const H245_CloseLogicalChannel& body);
			void on_request_channel_close(const H245_RequestChannelClose& body);
			void on_round_trip_delay_request(const H245_RoundTripDelayRequest& body);

			void on_miscellaneous_command(const H245_MiscellaneousCommand& body);
			void on_end_session_command(const H245_EndSessionCommand& body);
			void on_miscellaneous_indication(const H245_MiscellaneousIndication& body);
			void on_flow_control_indication(const H245_FlowControlIndication& body);
			void on_conference_indication(const H245_ConferenceIndication& body);
			// H.245 UserInputIndication（按键），转给 call::invoke_dtmf
			void on_user_input_indication(const H245_UserInputIndication& body);

			void on_h239_message(unsigned sub_message, const H245_ArrayOf_GenericParameter& params);
			void on_h239_flow_control_release_request(unsigned logical_channel,unsigned bit_rate);
			void on_h239_flow_control_release_response(unsigned logical_channel,bool rejected);
			void on_h239_presentation_request(unsigned logical_channel,unsigned symmetry_breaking,unsigned terminal_label);
			void on_h239_presentation_response(unsigned logical_channel,unsigned terminal_label,bool rejected);
			void on_h239_presentation_release(unsigned logical_channel,unsigned terminal_label);
			void on_h239_presentation_indication(unsigned logical_channel, unsigned terminal_label);
			void on_h239_presentation_role_changed(bool owned, bool active);
		protected:
			// 上层对挂起的 presentationTokenRequest 做出决定（io 线程）：发 presentationTokenResponse(Ack/Reject)
			virtual void handle_presentation_response(uint64_t request_id, bool accept);
		private:
			// 丢弃挂起的令牌申请（对端撤回、通话结束），返回是否确有挂起
			bool clear_h239_pending_request();
		private:
			void handle_read_h225(call_ptr call, const std::error_code& ec, std::size_t bytes);
			void handle_read_h245(call_ptr call, const std::error_code& ec, std::size_t bytes);
			void handle_accept_h245(call_ptr call, const std::error_code& ec, asio::ip::tcp::socket socket);
			void handle_timer(call_ptr call, const std::error_code& ec);
			void handle_connect_h245(call_ptr call, const std::error_code& ec);
		private:
			endpoint_ptr ep_;
			asio::ip::tcp::endpoint h225_addr_;
			std::shared_ptr<asio::ip::tcp::socket> h225_skt_;
			std::shared_ptr<asio::ip::tcp::socket> h245_skt_;
			asio::ip::tcp::acceptor h245_listen_;
			sys::ring_buffer<uint8_t> h225_buffer_;
			sys::ring_buffer<uint8_t> h245_buffer_;
			std::array<uint8_t, 10240> h225_recv_buffer_;
			std::array<uint8_t, 10240> h245_recv_buffer_;
			asio::sending_queue_ptr h225_sending_queue_;
			asio::sending_queue_ptr h245_sending_queue_;

			std::atomic<bool> active_;

			asio::steady_timer timer_;

			bool init_setup_ = false;
			bool init_facility_ = false;

			PString h245_address_;
			WORD h245_port_ = 0;
			asio::ip::tcp::endpoint h245_connect_ep_;
			bool h245_tunneling = false;   // 我方 H.225 消息里的 h245Tunneling 标志；穿越呼叫置 true 发起隧道协商，对端不支持时清回 false
			bool h245_tunnel_active_ = false; // 隧道已生效：H.245 经 H.225 收发，不再建 H.245 连接

			// H.460.18 穿越呼叫：终端注册在我方网守、由网守 SCI 通知后主动连进来的呼叫，终端在 NAT 之后。
			// 此时 H.245 不能由我方主动去连终端（它通告的多为私网地址），改为隧道或由终端连我方
			bool h460_traversal_ = false;
			bool connect_received_ = false;  // 已收到对端 Connect（穿越呼叫里终端可能早于 Connect 连入 H.245，接通以 Connect 为准）
			bool h245_started_ = false;      // H.245 已启动（连接建立或隧道生效），避免重复启动
			uint32_t call_ref_ = 0;
			rtpx::port_range_ptr h245_ports_;
			

			PGloballyUniqueID call_id_;
			PGloballyUniqueID conf_id_;
			unsigned int terminal_type_ = 50;
			DWORD determination_number_ = 0;
			int determination_tries = 0;
			master_slave_status_t master_slave_status_ = master_slave_status_t::indeterminate;

			std::vector<media_channel_t> local_channels_;
			std::vector<media_channel_t> remote_channels_;

			std::recursive_mutex opened_local_channels_mutex_;
			std::vector<media_channel_t> opened_local_channels_;
			std::recursive_mutex opened_remote_channels_mutex_;
			std::vector<media_channel_t> opened_remote_channels_;

			H235DiffieHellman dh_;
			std::atomic<uint32_t> request_seq_;

			std::shared_ptr<gk_client> gkclient_;

			int heartbeat_ = 0;
			int keyframe_ = 3;

			on_facility_t on_facility_event;

			bool     h239_control_ = false;
			unsigned h239_symmetry_breaking_ = 0;
			unsigned h239_token_channel_ = 0;
			unsigned h239_terminal_label_ = 0;
			bool content_support_ = false;              // 辅流（H.239）支持开关
			int video_max_bitrate_ = 0;                 // 视频码率上限 kbps，0=用 media_channel_t 默认值
			unsigned mcu_number_ = 0;
			unsigned terminal_number_ = 0;
			bool h239_token_owned_ = false;
			bool h239_remote_owned_ = false;            // 对端持有令牌（我方已 ack 对端请求或收到 OwnerIndication）

			// 挂起的对端令牌申请：已交给上层（on_presentation_request）决定、尚未应答。受 presentation_mutex_ 保护
			struct h239_pending_request_t
			{
				uint64_t id = 0;                 // 申请标识，0 表示没有挂起的申请
				unsigned logical_channel = 0;    // 申请里的辅流逻辑通道号，应答时原样带回
				unsigned terminal_label = 0;     // 申请方的终端标签，应答时原样带回
			} h239_pending_req_;

			std::atomic<bool> remote_ui_dtmf_{ false };	// 对端能力集声明了 UserInput dtmf（可收 signal 形式的按键）
			std::atomic<bool> remote_ui_any_{ false };	// 对端能力集声明了任意 UserInput 能力（收不收信令按键）
			bool tcs_ready_ = false;   //terminal_capability 是否完成, tcs交互只需要收到对方的能力集就可以进行推流了，不需要等双方完成
			bool msd_sent_ = false;   //对方已经回复了master_slave_determination_ack, 表示我已经发送成功
			bool msd_recv_ = true;   //我已经收到了对方的master_slave_determination，并且已经回复了ack

			std::atomic<bool> hangup_notified_{ false };	// 已回调过 on_hangup（notify_hangup 去重用）
			std::atomic<bool> remote_released_{ false };	// 对端已发 ReleaseComplete：呼叫在对端已释放，stop 时不再回发 H.245/H.225 结束消息
			// 对端发了 EndSessionCommand 后经过的定时器节拍（秒）；-1 表示没收到。
			// 收到后不立刻挂断，先等对端随后的 ReleaseComplete（它带释放原因，上层据此判断拒接/忙），等不到再按挂断处理
			int remote_end_session_ticks_ = -1;
		};

		
	}
}
