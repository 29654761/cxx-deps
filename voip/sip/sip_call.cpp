#include "sip_call.h"
#include "endpoint.h"
#include <sys2/util.h>
#include <sys2/string_util.h>

namespace voip
{
	namespace sip
	{
		sip_call::sip_call(endpoint_ptr ep, sip_connection_ptr con, const std::string& local_alias, const std::string& remote_alias, direction_t direction,
			const std::string& nat_address, int port, rtpx::port_range_ptr rtp_ports, bool stun)
			:call(local_alias,remote_alias,direction,nat_address,port,rtp_ports,ep->io_context(),ep->logger(),stun)
			,cseq_base_(1)
			,ep_(ep)
			,timer_(ep_->io_context())
			,stop_timer_(ep_->io_context())
			, active_(false)
		{
			con_tmp_ = con;
			call_type_ = call_type_t::sip;
			bfcp_transaction_id_ = 1;
		}

		sip_call::~sip_call()
		{
			if (log_)
			{
				std::string url = url_.to_string();
				log_->info("SIP call freed. url={}", url)->flush();
			}
		}

		// 纯 SIP 的 SDP 通常没有 a=setup（DTLS 协商属性），rtpx 的校验依赖它。
		// 这里对缺失 setup 的媒体注入安全默认值：offer 注入 actpass，answer 注入 passive，
		// 与 voip 侧应答里抹掉 a=setup（stp/sdp_setup_none 不序列化）的行为配套。
		static void ensure_setup(rtpx::sdp& sdp, sdp_type_t type)
		{
			for (auto itr = sdp.medias.begin(); itr != sdp.medias.end(); itr++)
			{
				if (itr->setup != sdp_setup_none)
					continue;
				itr->setup = (type == sdp_type_offer) ? sdp_setup_actpass : sdp_setup_passive;
			}
		}

		bool sip_call::add_audio_channel()
		{
			std::string mid = audio_mid_;
			if (mid.empty())
				mid = "audio";
			auto ms = rtp_->create_media_stream(media_type_audio, mid, false, "", "", rtp_trans_mode_sendrecv, false);
			if (!ms) {
				if (log_)
				{
					log_->error("SIP call {} start failed: create audio media stream '{}' failed (rtp port range exhausted?)",
						call_id_, mid)->flush();
				}
				return false;
			}
			ms->use_rtp_endpoint(use_rtp_address_);
			ms->use_rtcp_endpoint(use_rtp_address_);
			// 从全局能力集生成 send 格式（PCMA/PCMU/telephone-event）
			auto fmts = rtpx::media_capabilities::global().formats(media_type_audio);
			for (auto& fmt : fmts)
			{
				ms->add_local_format(fmt);
			}
			if (fmts.size() == 0)
			{
				if (log_)
				{
					log_->error("SIP call {} start failed: no audio formats in global capabilities", call_id_)->flush();
				}
				return false;
			}
			return true;
		}

		bool sip_call::add_video_channel()
		{
			std::string mid = video_mid_;
			if (mid.empty())
				mid = "video";
			auto ms = rtp_->create_media_stream(media_type_video, mid, false, "", "", rtp_trans_mode_sendrecv, false);
			if (!ms) {
				if (log_)
				{
					log_->error("SIP call {} start failed: create video media stream '{}' failed (rtp port range exhausted?)",
						call_id_, mid)->flush();
				}
				return false;
			}
			ms->use_rtp_endpoint(use_rtp_address_);
			ms->use_rtcp_endpoint(use_rtp_address_);
			// 从全局能力集生成 send 格式（H264/H265），带宽限制取当前配置
			auto fmts = rtpx::media_capabilities::global().formats(media_type_video);
			for (auto fmt : fmts)
			{
				fmt.fmtp.set_mbr(max_bitrate_);
				ms->add_local_format(fmt);
			}
			if (fmts.size() == 0)
			{
				if (log_)
				{
					log_->error("SIP call {} start failed: no video formats in global capabilities", call_id_)->flush();
				}
				return false;
			}
			return true;
		}

		bool sip_call::add_extend_video_channel()
		{
			// BFCP 声明需要本地端口，先绑定；失败则不建辅流，避免 offer 出现无 BFCP 的孤行
			if (!bind_bfcp_socket())
			{
				return false;
			}

			// 辅流视频（对应 h323 的 extend_video 通道）：mid 固定为 extend_video，
			// call::send_video_frame(is_extend=true) 按此 mid 发送辅流
			auto ms = rtp_->create_media_stream(media_type_video, "extend_video", false, "", "", rtp_trans_mode_sendrecv, false);
			if (!ms) {
				// 端口范围不足以再建一对时释放 BFCP socket，避免孤儿绑定占用端口
				bfcp_->stop();
				rtp_->release_port(bfcp_->local_port());
				bfcp_.reset();
				return false;
			}
			ms->use_rtp_endpoint(use_rtp_address_);
			ms->use_rtcp_endpoint(use_rtp_address_);
			// RFC 4796/4574：标记本行为辅流，label 与 BFCP 行的 mstrm 对应
			ms->set_content("slides");
			ms->set_label(std::to_string(bfcp_mstrm_));
			auto fmts = rtpx::media_capabilities::global().formats(media_type_video);
			for (auto fmt : fmts)
			{
				// 辅流带宽为主视频的一半，避免挤占主流
				fmt.fmtp.set_mbr(max_bitrate_ / 2);
				ms->add_local_format(fmt);
			}

			// BFCP application 行声明（RFC 4583）：floorid:2 mstrm:<label> 与 extend_video 的 a=label 关联
			bfcp_media_ = rtpx::sdp_media();
			bfcp_media_.media_type = media_type_application;
			bfcp_media_.protos = { "UDP", "BFCP" };
			bfcp_media_.app_data_type = "*";
			bfcp_media_.mid = "bfcp";
			bfcp_media_.has_rtp_address = true;
			bfcp_media_.rtp_address = nat_address_;
			bfcp_media_.rtcp_address = nat_address_;
			bfcp_media_.rtp_port = bfcp_->local_port();
			bfcp_media_.rtcp_port = bfcp_->local_port();
			bfcp_media_.trans_mode = rtp_trans_mode_sendrecv;
			bfcp_media_.attrs.push_back(rtpx::sdp_pair("floorctrl", "c-s", ":"));
			bfcp_media_.attrs.push_back(rtpx::sdp_pair("userid", std::to_string(bfcp_user_id_), ":"));
			bfcp_media_.attrs.push_back(rtpx::sdp_pair("confid", std::to_string(bfcp_conference_id_), ":"));
			bfcp_media_.attrs.push_back(rtpx::sdp_pair("floorid",
				std::to_string(bfcp_floor_id_) + " mstrm:" + std::to_string(bfcp_mstrm_), ":"));

			if (fmts.size() == 0)
			{
				bfcp_->stop();
				rtp_->release_port(bfcp_->local_port());
				bfcp_.reset();
				return false;
			}
			return true;
		}

		void sip_call::postprocess_local_sdp(rtpx::sdp& sdp)
		{
			sdp.bundle = false;
			sdp.o = "srtc 2371158016 0 IN IP4 " + nat_address_;
			sdp.b.push_back("CT:" + std::to_string(max_bitrate_));
			for (auto itr = sdp.medias.begin(); itr != sdp.medias.end(); itr++)
			{
				if (itr->media_type == media_type_application)
				{
					// BFCP 行协商成功：改写为本端 BFCP 服务地址并补充属性（否则保持 RFC 3264 拒绝行）
					if (bfcp_negotiated_ && itr->app_data_type == "BFCP" && bfcp_)
					{
						itr->rtp_address = nat_address_;
						itr->rtcp_address = nat_address_;
						itr->rtp_port = bfcp_->local_port();
						itr->rtcp_port = bfcp_->local_port();
						itr->attrs.clear();
						itr->attrs.push_back(rtpx::sdp_pair("floorctrl", "c-s", ":"));
						itr->attrs.push_back(rtpx::sdp_pair("userid", std::to_string(bfcp_user_id_), ":"));
						itr->attrs.push_back(rtpx::sdp_pair("confid", std::to_string(bfcp_conference_id_), ":"));
						itr->attrs.push_back(rtpx::sdp_pair("floorid",
							std::to_string(bfcp_floor_id_) + " mstrm:" + std::to_string(bfcp_mstrm_), ":"));
					}
					continue;
				}
				itr->protos.erase("UDP");
				itr->rtcp_rsize = false;
				itr->setup = sdp_setup_none;
				if (itr->media_type == media_type_video)
				{
					itr->b.push_back("AS:" + std::to_string(max_bitrate_));
				}

				// rtpx 不填充本端地址，这里补上 SDP 协商必需的地址与端口
				auto ms = rtp_->get_media_stream_by_mid(itr->mid);
				if (ms)
				{
					itr->rtp_address = nat_address_;
					itr->rtcp_address = nat_address_;
					itr->rtp_port = ms->local_rtp_port();
					itr->rtcp_port = ms->is_rtcp_mux() ? ms->local_rtp_port() : ms->local_rtcp_port();
				}
			}
		}

		std::string sip_call::id()const
		{
			return call_id_;
		}

		bool sip_call::start(bool audio,bool video, bool use_rtp_address)
		{
			std::lock_guard<std::recursive_mutex> lk(mutex_);
			bool experted = false;
			if (!active_.compare_exchange_strong(experted, true))
				return true;

			this->use_rtp_address(use_rtp_address);
			set_con(con_tmp_);
			con_tmp_.reset();

			auto con = get_con();
			if (!con)
			{
				if (log_)
				{
					log_->error("SIP call start failed: no connection. id={}, url={}", call_id_, url_.to_string())->flush();
				}
				stop(call::reason_code_t::sip_connect_failed);
				return false;
			}
			auto self = shared_from_this();
			if (!con->start())
			{
				if (log_)
				{
					log_->error("SIP call start failed: connection start failed (see SIP connection log). id={}, url={}",
						call_id_, url_.to_string())->flush();
				}
				stop(call::reason_code_t::sip_connect_failed);
				return false;
			}

			if (direction_ == direction_t::outgoing)
			{
				// 主叫方从能力集构建 offer；应答方的媒体流由 answer() 里的 set_remote_sdp(offer) 依据对端 offer 创建
				if (audio)
				{
					if (!add_audio_channel())
					{
						stop(call::reason_code_t::error);
						return false;
					}
				}
				if (video)
				{
					if (!add_video_channel())
					{
						stop(call::reason_code_t::error);
						return false;
					}
					// 辅流支持：offer 带第二条 video（mid=extend_video，a=content:slides）与 BFCP application 行
					if (content_support_ && !add_extend_video_channel())
					{
						content_support_ = false;
						if (log_)
						{
							log_->info("SIP call {}: extend video unavailable, offer without presentation", call_id_)->flush();
						}
					}
				}

				if (!invite())
				{
					stop(call::reason_code_t::error);
					return false;
				}
			}
			else if (direction_ == direction_t::incoming)
			{
				trying(invite_);
				ringing(invite_);

				sip_address contact = invite_.contact();
				sip_address from = invite_.from();
				
				std::string url = invite_.url();
				voip_uri called_uri(url);

				remote_alias_ = from.url.username;
				if (remote_alias_.empty())
				{
					remote_alias_ = contact.display;
				}

				std::string remote_addr = contact.url.host;
				int remote_port = contact.url.port;
				if (remote_port == 0)
					remote_port = 5060;

				if (on_incoming_call)
				{
					on_incoming_call(self, local_alias_, remote_alias_, called_uri.username, remote_addr, remote_port, is_gk_client_);
				}
			}


			timer_.expires_after(std::chrono::milliseconds(1000));
			timer_.async_wait(std::bind(&sip_call::handle_timer, this, self, std::placeholders::_1));
			

			return true;
		}

		void sip_call::stop(voip::call::reason_code_t reason)
		{
			bool experted = true;
			if (!active_.compare_exchange_strong(experted, false))
				return;

			if (log_)
			{
				log_->info("SIP call stop: id={} dir={} got_ack={} invite_pending={} got_bye={}",
					call_id_, direction_ == direction_t::outgoing ? "outgoing" : "incoming",
					got_ack, invite_pending_, got_bye)->flush();
			}

			cancel_dtmf();
			rtp_->stop();
			stop_bfcp();
			std::error_code ec;
			timer_.cancel(ec);

			sip_connection_ptr con = get_con();
			if (!con && log_)
			{
				log_->warn("SIP call {} stop: connection lost, cannot send hangup signaling", call_id_)->flush();
			}
			if (con)
			{
				if (got_ack)
				{
					// 对话已确认（发出/收到 ACK）：只能用 BYE 结束。只发一次：TCP 由传输层保证送达，
					// 此前重试 3 次且每次原地 sleep 1 秒，会把调用线程阻塞数秒（同目标并发拨号曾被连带卡 3 秒）
					if (!got_bye)
						bye();
				}
				else if (direction_ == direction_t::outgoing && invite_pending_)
				{
					// 主叫且 INVITE 尚未接通：发 CANCEL 撤销未决 INVITE（RFC 3261 §9），同样只发一次
					if (!got_invite_final_rsp)
						cancel();
				}
				else if (direction_ == direction_t::incoming && !got_invite_final_rsp)
				{
					// 被叫且尚未应答：给未决 INVITE 回 603 拒绝，终止事务
					refuse();
				}
			}

			// 收尾（关连接/清引用/销毁回调）延后 500ms 在 io 线程执行，不再原地 sleep 等待：
			// 1) sending_queue 是异步写出，立刻关 socket 会掐断刚排队的 BYE/CANCEL；
			// 2) 这个窗口同时给对端回终极响应/BYE 留时间（替代原先的重试等待）。
			// 用独立的 stop_timer_：与 1 秒心跳 timer_ 共用一个对象会被心跳重挂取消，收尾就丢了
			auto self = shared_from_this();
			stop_timer_.expires_after(std::chrono::milliseconds(500));
			stop_timer_.async_wait(std::bind(&sip_call::handle_stop_teardown, this, self, con, reason, std::placeholders::_1));
		}

		void sip_call::handle_stop_teardown(call_ptr call, sip_connection_ptr con, voip::call::reason_code_t reason, const std::error_code& ec)
		{
			if (ec)
				return;

			// 先清引用再关连接：con->stop() 会触发 remove_connection → endpoint::handle_close，
			// 按连接对象匹配时本呼叫已不持有该连接，不会又被回调 stop 进来
			clear_con();
			if (!is_gk_client_)
			{
				if (con)
				{
					con->stop();
				}
			}
			if (on_destroy)
			{
				on_destroy(call, reason);
			}
		}


		bool sip_call::require_keyframe()
		{
			rtp_->require_keyframe();
			return true;
		}

		bool sip_call::require_keyframe(const std::string& mid)
		{
			// rtp_session 已支持按 mid 只对单条视频流发 PLI，避免波及其他视频流
			return rtp_->require_keyframe(mid);
		}

		bool sip_call::set_invite(const sip_message& invite)
		{
			invite_ = invite;
			call_id_ = invite_.call_id();
			invite.from().get("tag", other_tag_);
			invite.to().get("tag", my_tag_);
			url_.parse(invite_.url());

			invite_.headers.get("Record-Route", record_route_);

			// 对端 Contact（远程目标）：后续 ACK/BYE/OPTIONS 的 Request-Line 用它构造
			remote_target_ = invite_.contact().url;
			return true;
		}

		bool sip_call::answer()
		{
			rtpx::sdp remote_sdp;
			if (!remote_sdp.parse(invite_.body))
			{
				auto con = get_con();
				if (con)
				{
					auto rsp = ep_->create_response(invite_, nullptr,true);
					rsp.set_status("400");
					rsp.set_msg("BadRequest");
					for(auto itr=record_route_.begin();itr!=record_route_.end();itr++)
					{
						rsp.headers.add("Record-Route", *itr);
					}
					con->send_message(rsp);
				}
				return false;
			}
			ensure_setup(remote_sdp, sdp_type_offer);
			if (!rtp_->set_remote_sdp(remote_sdp, sdp_type_offer))
			{
				if (log_)
				{
					log_->error("SIP answer set_remote_sdp failed")->flush();
				}
				return false;
			}

			// 对端 offer 携带 BFCP 行时启用辅流协商（自适应，无需本端开关）
			start_bfcp(remote_sdp);

			rtpx::sdp sdp;
			if (!rtp_->create_answer(sdp))
			{
				return false;
			}
			postprocess_local_sdp(sdp);

			auto self = shared_from_this();
			for (auto itr = sdp.medias.begin(); itr != sdp.medias.end(); itr++)
			{
				// 应用媒体（BFCP/H.224 等）已按 RFC 3264 拒绝，不向应用层回调
				if (itr->media_type == media_type_application)
				{
					continue;
				}
				if (on_open_media)
				{
					on_open_media(self, itr->media_type, itr->mid);
				}
			}

			std::string s = sdp.to_string();
			if (!invite_rsp(invite_, s))
			{
				return false;
			}

			// 已对 INVITE 发出 200 OK：其后收到的 ACK 是接通确认（区别于 487/603 的 ACK）
			answered_ = true;

			rtp_->start();
			return true;
		}

		bool sip_call::refuse()
		{
			auto con = get_con();
			if (!con)
				return false;
			if (got_invite_final_rsp)
				return true;	// 已回过终极响应（如 487），不能再对同一 INVITE 重复回

			auto rsp = ep_->create_response(invite_, nullptr, true);
			// To 带上我方 tag（180 里已带），与 ringing()/invite_rsp() 保持一致
			sip_address to = invite_.to();
			if (!my_tag_.empty()) {
				to.set("tag", my_tag_);
			}
			rsp.set_to(to);
			rsp.set_call_id(call_id_);
			rsp.set_status("603");
			rsp.set_msg("Decline");
			bool ok = con->send_message(rsp);
			if (log_)
			{
				log_->info("SIP call {} refuse (603): {}", call_id_, ok ? "ok" : "failed")->flush();
			}
			got_invite_final_rsp = true;
			return true;
		}

		bool sip_call::request_presentation_role()
		{
			if (!bfcp_ || !bfcp_negotiated_ || bfcp_owned_ || bfcp_pending_)
			{
				return false;
			}
			uint16_t tid = make_bfcp_transaction_id();
			bfcp_pending_transaction_ = tid;
			bfcp_pending_ = true;
			// 新申请的 Floor Request ID 由对端在应答里分配，清掉上一次残留的，避免撤销时 FloorRelease 带错 ID
			bfcp_floor_request_id_ = 0;
			// FloorRequest = 我方请求辅流令牌（对齐 h323 send_h239_presentation_request）
			bfcp_->send(bfcp::build_floor_request(bfcp_conference_id_, tid, bfcp_user_id_, bfcp_floor_id_, bfcp_user_id_));
			return true;
		}

		void sip_call::release_presentation_role()
		{
			if (!bfcp_ || !bfcp_negotiated_)
			{
				return;
			}
			if (!bfcp_owned_ && !bfcp_pending_)
			{
				return;
			}
			// FloorRelease 释放令牌/取消进行中的请求（RFC 4582 §10.2）
			if (bfcp_floor_request_id_ > 0)
			{
				uint16_t tid = make_bfcp_transaction_id();
				bfcp_->send(bfcp::build_floor_release(bfcp_conference_id_, tid, bfcp_user_id_, bfcp_floor_request_id_));
			}
			bfcp_owned_ = false;
			bfcp_pending_ = false;
			bfcp_pending_transaction_ = 0;
			// 对齐 h323 release 回调语义：(was_owner=true, active=false)
			on_bfcp_presentation_role_changed(true, false);
		}

		bool sip_call::has_presentation_role()
		{
			return bfcp_owned_;
		}

		bool sip_call::cancel_presentation_request()
		{
			if (!bfcp_ || !bfcp_negotiated_ || !bfcp_pending_ || bfcp_owned_)
			{
				return false;
			}
			// 记下被撤销的申请：对端可能已经在处理，之后迟到的授予要认出来并交还（见 handle_cancelled_floor_request_status）
			bfcp_cancelled_ = true;
			bfcp_cancelled_transaction_ = bfcp_pending_transaction_;
			bfcp_cancelled_floor_request_id_ = bfcp_floor_request_id_;
			// RFC 4582：FloorRelease 带 FLOOR-REQUEST-ID 撤销仍在 pending 的请求。
			// ID 由对端在应答（Pending/Accepted）里分配，对端一直没应答时拿不到，只能复位本地
			if (bfcp_floor_request_id_ > 0)
			{
				uint16_t tid = make_bfcp_transaction_id();
				bfcp_->send(bfcp::build_floor_release(bfcp_conference_id_, tid, bfcp_user_id_, bfcp_floor_request_id_));
			}
			if (log_)
			{
				log_->info("BFCP: cancel pending floor request, transaction={}, floor_request_id={}",
					bfcp_pending_transaction_, bfcp_floor_request_id_)->flush();
			}
			bfcp_pending_ = false;
			bfcp_pending_transaction_ = 0;
			bfcp_floor_request_id_ = 0;
			return true;
		}

		bool sip_call::handle_cancelled_floor_request_status(const bfcp::message& msg, uint8_t status)
		{
			if (!bfcp_cancelled_)
			{
				return false;
			}
			// 认定为已撤销申请的消息：事务号或 Floor Request ID 对得上；或者我方既没在申请也没持有令牌时，
			// 对端通知把 floor 授予了我方（BENEFICIARY-ID 是我们）
			bool match = (msg.transaction_id != 0 && msg.transaction_id == bfcp_cancelled_transaction_)
				|| (msg.floor_request_id != 0 && msg.floor_request_id == bfcp_cancelled_floor_request_id_)
				|| (msg.transaction_id == 0 && !bfcp_pending_ && !bfcp_owned_
					&& msg.beneficiary_id != 0 && msg.beneficiary_id == bfcp_user_id_);
			if (!match)
			{
				return false;
			}
			if (status == bfcp::st_granted)
			{
				// 撤销后对端还是授予了：立即交还，不让对端以为我方在共享（重发一次 FloorRelease 也无害）。不回调上层
				if (msg.floor_request_id > 0)
				{
					uint16_t tid = make_bfcp_transaction_id();
					bfcp_->send(bfcp::build_floor_release(bfcp_conference_id_, tid, bfcp_user_id_, msg.floor_request_id));
				}
				if (log_)
				{
					log_->info("BFCP: late grant of cancelled floor request, released, floor_request_id={}", msg.floor_request_id)->flush();
				}
				bfcp_cancelled_ = false;
				bfcp_cancelled_transaction_ = 0;
				bfcp_cancelled_floor_request_id_ = 0;
			}
			else if (status == bfcp::st_pending || status == bfcp::st_accepted)
			{
				// 撤销时还不知道 Floor Request ID、现在才拿到：补发 FloorRelease 撤销它；继续记着，防后面还有授予
				if (msg.floor_request_id > 0 && msg.floor_request_id != bfcp_cancelled_floor_request_id_)
				{
					uint16_t tid = make_bfcp_transaction_id();
					bfcp_->send(bfcp::build_floor_release(bfcp_conference_id_, tid, bfcp_user_id_, msg.floor_request_id));
					bfcp_cancelled_floor_request_id_ = msg.floor_request_id;
					if (log_)
					{
						log_->info("BFCP: late status of cancelled floor request, release sent, floor_request_id={}", msg.floor_request_id)->flush();
					}
				}
			}
			else
			{
				// 拒绝/已释放/已取消/收回：这次申请彻底结束
				if (log_)
				{
					log_->debug("BFCP: cancelled floor request finished, status={}", (int)status)->flush();
				}
				bfcp_cancelled_ = false;
				bfcp_cancelled_transaction_ = 0;
				bfcp_cancelled_floor_request_id_ = 0;
			}
			return true;
		}

		bool sip_call::has_presentation_capability()
		{
			return bfcp_ && bfcp_negotiated_;
		}

		bool sip_call::revoke_presentation_role()
		{
			if (!bfcp_ || !bfcp_negotiated_ || bfcp_owned_)
			{
				return false;
			}

			// 对端申请还挂着没给结果：直接回 Denied，申请作废
			bfcp_pending_request_t pending;
			{
				std::lock_guard<std::mutex> lk(presentation_mutex_);
				pending = bfcp_pending_req_;
				bfcp_pending_req_ = bfcp_pending_request_t();
			}
			if (pending.id != 0)
			{
				if (log_)
				{
					log_->info("BFCP: revoke: deny pending floor request, request_id={}, user={}", pending.id, pending.user_id)->flush();
				}
				bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, 0, pending.user_id,
					pending.floor_request_id, pending.floor_id, bfcp::st_denied));
				return true;
			}

			// 只有我方作为主席授予的令牌才能收回；对端自己当主席（FloorStatus 推送）时无权收回
			if (!bfcp_remote_owned_ || !bfcp_remote_granted_by_us_)
			{
				if (log_)
				{
					log_->info("BFCP: revoke skipped, remote_owned={}, granted_by_us={}", bfcp_remote_owned_, bfcp_remote_granted_by_us_)->flush();
				}
				return false;
			}
			// 主席收回令牌：FloorRequestStatus(Revoked) 通知（RFC 4582 §13.1），事务号 0 表示服务端发起
			bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, 0, bfcp_remote_user_id_,
				bfcp_remote_floor_request_id_, bfcp_floor_id_, bfcp::st_revoked));
			if (log_)
			{
				log_->info("BFCP: revoke floor from user={}, floor_request_id={}", bfcp_remote_user_id_, bfcp_remote_floor_request_id_)->flush();
			}
			bfcp_remote_owned_ = false;
			bfcp_remote_granted_by_us_ = false;
			bfcp_remote_floor_request_id_ = 0;
			// 对端收到 Revoked 后不会再发 FloorRelease，这里直接按对端释放回调 (owned=false, active=false)
			on_bfcp_presentation_role_changed(false, false);
			return true;
		}

		bool sip_call::clear_bfcp_pending_request()
		{
			std::lock_guard<std::mutex> lk(presentation_mutex_);
			bool had = bfcp_pending_req_.id != 0;
			bfcp_pending_req_ = bfcp_pending_request_t();
			return had;
		}

		void sip_call::handle_presentation_response(uint64_t request_id, bool accept)
		{
			bfcp_pending_request_t pending;
			{
				std::lock_guard<std::mutex> lk(presentation_mutex_);
				if (bfcp_pending_req_.id == 0 || bfcp_pending_req_.id != request_id)
				{
					if (log_)
					{
						log_->info("BFCP: floor request response ignored, request_id={} is stale", request_id)->flush();
					}
					return;
				}
				pending = bfcp_pending_req_;
				bfcp_pending_req_ = bfcp_pending_request_t();
			}
			if (!active_ || !bfcp_)
			{
				return;
			}

			bool grant = accept;
			// 等待期间我方拿到了令牌或发起了申请（我方要发辅流）：不能再交给对端
			if (grant && (bfcp_owned_ || bfcp_pending_))
			{
				grant = false;
			}
			// 最终结果以通知形式发出（事务号 0；RFC 4582 §13.1：先回 Pending，决定后再发 FloorRequestStatus）
			bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, 0, pending.user_id,
				pending.floor_request_id, pending.floor_id, grant ? bfcp::st_granted : bfcp::st_denied));
			if (log_)
			{
				log_->info("BFCP: floor request decided, grant={}, upper_accept={}, request_id={}, user={}, floor_request_id={}",
					grant, accept, request_id, pending.user_id, pending.floor_request_id)->flush();
			}
			if (grant)
			{
				// 同立即授予分支：对齐 h323 授予对端后的回调 (owned=false, active=true)
				bfcp_remote_user_id_ = pending.user_id;
				bfcp_remote_floor_request_id_ = pending.floor_request_id;
				bfcp_remote_owned_ = true;
				bfcp_remote_granted_by_us_ = true;
				on_bfcp_presentation_role_changed(false, true);
			}
		}

		void sip_call::on_bfcp_presentation_role_changed(bool owned, bool active)
		{
			if (on_presentation_role_changed)
			{
				auto self = shared_from_this();
				on_presentation_role_changed(self, owned, active);
			}
		}

		bool sip_call::remote_addr(std::string& ip, int& port)
		{
			auto con = this->get_con();
			if (!con)
				return false;
			return con->remote_address(ip, port);
		}

		std::string sip_call::con_id()const
		{
			auto con = get_con();
			if (!con)
				return "";
			return con->id();
		}

		void sip_call::on_re_invite(const sip_message& msg)
		{
			rtpx::sdp sdp;
			if (!sdp.parse(msg.body))
			{
				if (log_)
				{
					log_->error("Parse re-INVITE SDP failed")->flush();
				}
				return;
			}

			// 记录现有流的本地端口，重协商时保持端口不变（复用已绑定的 transport）
			std::map<std::string, std::pair<uint16_t, uint16_t>> prefer_ports;
			auto mss = rtp_->media_streams();
			for (auto itr = mss.begin(); itr != mss.end(); itr++)
			{
				prefer_ports[(*itr)->mid()] = std::make_pair((*itr)->local_rtp_port(), (*itr)->local_rtcp_port());

				if (on_close_media)
				{
					on_close_media(shared_from_this(), (*itr)->media_type(), (*itr)->mid());
				}
			}

			ensure_setup(sdp, sdp_type_offer);
			if (!rtp_->set_remote_sdp(sdp, sdp_type_offer, prefer_ports))
			{
				if (log_)
				{
					log_->error("re-INVITE SDP set_remote_sdp failed")->flush();
				}
				return;
			}

			// re-INVITE 携带/变更 BFCP 行时更新协商
			start_bfcp(sdp);

			rtpx::sdp answer;
			if (!rtp_->create_answer(answer))
			{
				return;
			}
			postprocess_local_sdp(answer);
			for (auto itr = answer.medias.begin(); itr != answer.medias.end(); itr++)
			{
				// 应用媒体（BFCP/H.224 等）已按 RFC 3264 拒绝，不向应用层回调
				if (itr->media_type == media_type_application)
				{
					continue;
				}
				if (on_open_media)
				{
					auto self = shared_from_this();
					on_open_media(self, itr->media_type, itr->mid);
				}
			}

			auto con = get_con();
			if (con)
			{
				auto rsp = ep_->create_response(msg, nullptr, false);
				for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
				{
					rsp.headers.add("Record-Route", *itr);
				}
				rsp.set_content_type("application/sdp");
				rsp.set_body(answer.to_string());
				con->send_message(rsp);
			}
		}

		void sip_call::on_trying(const sip_message& msg)
		{

		}

		void sip_call::on_ringing(const sip_message& msg)
		{
			sip_address remote_contact;
			if (msg.contact(remote_contact))
			{
				remote_alias_ = remote_contact.url.username;
				if (remote_alias_.empty())
				{
					remote_alias_ = remote_contact.display;
				}
				// 对端目标地址随 1xx 响应的 Contact 刷新
				remote_target_ = remote_contact.url;
			}

			if (on_remote_ringing)
			{
				auto self = shared_from_this();
				on_remote_ringing(self);
			}
		}

		// 对端 183（Session Progress）：呼叫仍在进行，不能按失败挂断。
		// 正文常携带早媒体 SDP（回铃音/彩铃），按 answer 应用以便提前收流；
		// 状态通知复用 on_remote_ringing（部分对端只发 183 不发 180）
		void sip_call::on_progress(const sip_message& msg)
		{
			sip_address remote_contact;
			if (msg.contact(remote_contact))
			{
				remote_alias_ = remote_contact.url.username;
				if (remote_alias_.empty())
				{
					remote_alias_ = remote_contact.display;
				}
				// 对端目标地址随 1xx 响应的 Contact 刷新
				remote_target_ = remote_contact.url;
			}

			// 对端 tag 随首个带 tag 的响应确立，供后续 ACK/BYE 组包使用（与 200 路径一致）
			msg.to().get("tag", other_tag_);

			// 早媒体按 answer 应用，set_remote_sdp 内部会启动收流；
			// BFCP 等最终协商仍以 200 的 answer 为准，这里不处理
			rtpx::sdp sdp;
			if (sdp.parse(msg.body))
			{
				ensure_setup(sdp, sdp_type_answer);
				rtp_->set_remote_sdp(sdp, sdp_type_answer);
				if (log_)
				{
					log_->info("SIP early media SDP applied from 183")->flush();
				}
			}

			if (on_remote_ringing)
			{
				auto self = shared_from_this();
				on_remote_ringing(self);
			}
		}

		void sip_call::on_ack(const sip_message& msg)
		{
			if (!got_ack)
			{
				got_ack = true;
				// 只有应答（200 OK）后的 ACK 才是接通；487/603 的 ACK 仅是对端确认事务终止，
				// 不能触发 connected（否则呼叫被取消/拒绝后上层仍会按接通处理）
				if (answered_)
				{
					auto self = shared_from_this();
					invoke_connected();
				}
			}
		}

		// 解析 SIP INFO 里的按键，支持两种常见格式：
		//   Content-Type: application/dtmf-relay   正文 "Signal=5\r\nDuration=160\r\n"（Duration 单位毫秒）
		//   Content-Type: application/dtmf         正文 "5"
		// Signal 一般是按键字符本身，个别设备用 RFC 4733 事件码（10=*、11=#、12-15=A-D），两种都兼容。
		static bool parse_info_dtmf(const std::string& content_type, const std::string& body, char& digit, int& duration_ms)
		{
			// 去掉 Content-Type 里的参数（如 ;charset=utf-8）
			std::string ct = content_type.substr(0, content_type.find(';'));
			sys::string_util::trim(ct);

			std::string signal;
			duration_ms = 0;
			if (sys::string_util::icasecompare(ct, "application/dtmf-relay"))
			{
				auto lines = sys::string_util::split(body, "\n");
				for (auto line : lines)
				{
					size_t pos = line.find('=');
					if (pos == std::string::npos)
						continue;
					std::string key = line.substr(0, pos);
					std::string val = line.substr(pos + 1);
					sys::string_util::trim(key);
					sys::string_util::trim(val);
					if (sys::string_util::icasecompare(key, "Signal"))
					{
						signal = val;
					}
					else if (sys::string_util::icasecompare(key, "Duration"))
					{
						duration_ms = atoi(val.c_str());
					}
				}
			}
			else if (sys::string_util::icasecompare(ct, "application/dtmf"))
			{
				signal = body;
				sys::string_util::trim(signal);
			}
			else
			{
				return false;
			}

			if (signal.size() == 1)
			{
				digit = signal[0];
				return true;
			}
			if (signal.size() == 2 && isdigit((unsigned char)signal[0]) && isdigit((unsigned char)signal[1]))
			{
				// 事件码形式 "10"~"15"
				digit = call::dtmf_event_to_digit((uint8_t)atoi(signal.c_str()));
				return digit != 0;
			}
			return false;
		}

		void sip_call::on_info(const sip_message& msg)
		{
			auto con = get_con();
			if (con)
			{
				sip_address contact;
				make_contact(contact);
				auto rsp = ep_->create_response(msg, &contact,false);
				for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
				{
					rsp.headers.add("Record-Route", *itr);
				}
				con->send_message(rsp);
			}

			// 对端通过 SIP INFO 发送的按键（未协商 telephone-event 时常见）
			char digit = 0;
			int duration_ms = 0;
			if (parse_info_dtmf(msg.content_type(), msg.body, digit, duration_ms))
			{
				invoke_dtmf(digit, duration_ms);
			}
		}

		void sip_call::on_bye(const sip_message& msg)
		{
			got_bye = true;
			auto con = get_con();
			if (con)
			{
				auto rsp = ep_->create_response(msg, nullptr, false);
				for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
				{
					rsp.headers.add("Record-Route", *itr);
				}
				con->send_message(rsp);
			}
			if (on_hangup)
			{
				auto self = shared_from_this();
				on_hangup(self, call::reason_code_t::hangup);
			}
		}

		// 对端（主叫方）撤销其呼入 INVITE（RFC 3261 §9.2）：回 CANCEL 200 + 原 INVITE 487，
		// 并通知上层呼叫被取消（此前完全没有处理 CANCEL，主叫取消后网关侧设备僵死到超时收割）
		void sip_call::on_cancel(const sip_message& msg)
		{
			if (log_)
			{
				log_->info("SIP call {} received CANCEL (got_ack={} answered={})", call_id_, got_ack, answered_)->flush();
			}
			auto con = get_con();
			if (!con)
				return;

			// CANCEL 只作用于未接通的 INVITE；对话已确认后收到 CANCEL 与事务不符，回 481
			if (got_ack)
			{
				auto rsp = ep_->create_response(msg, nullptr, false);
				rsp.set_status("481");
				rsp.set_msg("Call/Transaction Does Not Exist");
				con->send_message(rsp);
				return;
			}

			auto rsp = ep_->create_response(msg, nullptr, false);
			rsp.set_status("200");
			rsp.set_msg("OK");
			con->send_message(rsp);

			// 原发 INVITE 必须回 487 终止事务（此后不能再对 INVITE 发其他终极响应）
			if (!got_invite_final_rsp)
			{
				got_invite_final_rsp = true;
				auto rsp487 = ep_->create_response(invite_, nullptr, true);
				rsp487.set_status("487");
				rsp487.set_msg("Request Terminated");
				sip_address to = invite_.to();
				if (!my_tag_.empty()) {
					to.set("tag", my_tag_);
				}
				rsp487.set_to(to);
				con->send_message(rsp487);
			}

			// 未应答时呼叫已被对端取消，通知上层清理（已应答的通话不受 CANCEL 影响，等 BYE）
			if (!answered_)
			{
				invoke_hangup(call::reason_code_t::hangup);
			}
		}

		void sip_call::on_decline(const sip_message& msg)
		{
			got_bye = true;
			// 603 Decline：对端拒接（on_hangup 仍按 busy 回调，保持原有行为），状态码留给上层细分
			set_invite_final_response(msg);
			// INVITE 事务已因 603 终结：对话从未确认（got_ack 不置位），停止任何未决事务的收尾动作
			invite_pending_ = false;
			got_invite_final_rsp = true;
			auto con = get_con();
			if (con)
			{
				auto rsp = ep_->create_response(msg, nullptr, false);
				for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
				{
					rsp.headers.add("Record-Route", *itr);
				}
				con->send_message(rsp);
				auto self = shared_from_this();
				ack(msg);
			}

			if (on_hangup)
			{
				auto self = shared_from_this();
				on_hangup(self, call::reason_code_t::busy);
			}
		}

		void sip_call::set_invite_final_response(const sip_message& msg)
		{
			final_response_t rsp;
			std::string status = msg.status();
			rsp.code = atoi(status.c_str());
			rsp.text = "SIP/2.0 " + status + " " + msg.msg();
			set_final_response(rsp);
		}

		void sip_call::on_options(const sip_message& msg)
		{
			auto con = get_con();
			if (con)
			{
				auto rsp = ep_->create_response(msg, nullptr, false);
				for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
				{
					rsp.headers.add("Record-Route", *itr);
				}
				con->send_message(rsp);
			}
		}

		void sip_call::on_response(const sip_message& msg)
		{
			uint32_t cseq = 0;
			std::string method;
			msg.get_cseq(cseq, method);
			std::string status = msg.status();

			// 1xx 临时响应：呼叫仍在建立，不能按失败挂断。
			// 100/180 已由 endpoint 分发到 on_trying/on_ringing，这里兜住 183 及其余 1xx
			if (status.size() == 3 && status[0] == '1')
			{
				// 183 仅对 INVITE 有意义（早媒体/呼叫进行中）
				if (status == "183" && strcasecmp(method.c_str(), "INVITE") == 0)
				{
					on_progress(msg);
				}
				return;
			}

			if (status != "200")
			{
				if (log_)
				{
					std::string smsg = msg.msg();
					log_->error("Device response failed: status={},message={}", status, smsg)->flush();
				}

				uint32_t seq = 0;
				std::string method;
				msg.get_cseq(seq, method);
				// INVITE 收到 4xx-6xx 终极响应：事务终结，必须回 ACK（RFC 3261 §17.1.1.2），
				// 否则对端按 T1 重传响应直至 Timer H（32s）。603 已由 endpoint 分发到 on_decline，不经过这里
				if (strcasecmp(method.c_str(), "INVITE") == 0)
				{
					invite_pending_ = false;
					got_invite_final_rsp = true;
					ack(msg);
					// 记下终极响应，上层据状态码区分忙（486）、无应答（408/480）、不可达（404/5xx）等
					set_invite_final_response(msg);
				}
				// OPTIONS 心跳与 INFO 按键被拒（如 415/501 不支持）不影响通话，不挂断
				if (method != "OPTIONS" && method != "INFO")
				{
					if (on_hangup)
					{
						auto self = shared_from_this();
						on_hangup(self, call::reason_code_t::error);
					}
				}
				return;
			}

			if (strcasecmp(method.c_str(), "INVITE") == 0)
			{
				sip_address remote_contact;
				if (msg.contact(remote_contact))
				{
					remote_alias_ = remote_contact.url.username;
					if (remote_alias_.empty())
					{
						remote_alias_ = remote_contact.display;
					}
					// 200 OK 的 Contact 即远程目标，后续 ACK/BYE/OPTIONS 的 Request-Line 用它构造
					remote_target_ = remote_contact.url;
				}
				msg.headers.get("Record-Route", record_route_);

				rtpx::sdp sdp;
				if (sdp.parse(msg.body))
				{
					ensure_setup(sdp, sdp_type_answer);
					rtp_->set_remote_sdp(sdp, sdp_type_answer);
					// 对端 answer 的 BFCP 行携带其服务端地址，完成辅流协商
					start_bfcp(sdp);
				}
				auto self = shared_from_this();
				for (auto itr = sdp.medias.begin(); itr != sdp.medias.end(); itr++)
				{
					if (on_open_media)
					{
						on_open_media(self, itr->media_type, itr->mid);
					}
				}

				msg.from().get("tag", my_tag_);
				msg.to().get("tag", other_tag_);
				ack(msg);
				// 200 OK 已确认对话（此前该标记在 ack() 里无条件置位，603 等非 2xx 路径会误判）
				got_ack = true;

				rtp_->start();
			}
			else if (strcasecmp(method.c_str(), "BYE") == 0)
			{
				got_bye = true;
			}
			else if (strcasecmp(method.c_str(), "CANCEL") == 0)
			{
				// 我方 CANCEL 被对端接受，未决 INVITE 已撤销
				got_invite_final_rsp = true;
			}
		}

		void sip_call::on_update(const sip_message& msg)
		{
			auto con = get_con();
			if (con)
			{
				sip_address contact;
				make_contact(contact);
				auto rsp = ep_->create_response(msg, &contact, false);
				for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
				{
					rsp.headers.add("Record-Route", *itr);
				}
				con->send_message(rsp);
			}
		}

		bool sip_call::invite()
		{
			auto con = get_con();
			if (!con)
			{
				if (log_)
				{
					log_->error("SIP call {} invite failed: no connection", call_id_)->flush();
				}
				return false;
			}
			//url_.SetScheme
			uint32_t cseq = get_cseq();
			std::string branch = endpoint::create_branch();
			my_tag_ = endpoint::create_tag();
			sip_address from,to;
			from.url.username = local_alias_;
			from.url.host = nat_address_;
			from.url.port = local_port_;
			from.set("tag", my_tag_);
			to.url=url_;
			if (!other_tag_.empty()) {
				to.url.set("tag", other_tag_);
			}

			// 记录 INVITE 事务参数：未接通挂断时 CANCEL 必须复用（branch/cseq/To 逐字节一致）
			invite_branch_ = branch;
			invite_cseq_ = cseq;
			invite_to_ = to;
			invite_pending_ = true;

			sip_address contact;
			make_contact(contact);

			std::vector<sip_via> vias;
			vias.emplace_back(con->is_tcp(), nat_address_, local_port_, "", 0, branch);

			sip_message req = ep_->create_request("INVITE", url_, cseq, from,to, &contact,vias, true);
			req.set_call_id(call_id_);
			req.set_content_type("application/sdp");

			// offer 的 rtpmap 来自能力集（含 telephone-event），对端应答后按交集协商
			rtpx::sdp sdp;
			if (!rtp_->create_offer(sdp))
			{
				if (log_)
				{
					log_->error("SIP call {} invite failed: create sdp offer failed", call_id_)->flush();
				}
				return false;
			}
			postprocess_local_sdp(sdp);
			if (content_support_ && bfcp_media_.media_type == media_type_application)
			{
				// 辅流：追加 add_extend_video_channel 生成的 BFCP application 行
				sdp.medias.push_back(bfcp_media_);
			}
			std::string s = sdp.to_string();
			//std::stringstream ss;
			//ss << "v=0\r\n";
			//ss << "o=- 20005 20005 IN IP4 125.118.73.10\r\n";
			//ss << "s=SDP data\r\n";
			//ss << "c=IN IP4 125.118.73.10\r\n";
			//ss << "b=AS:2048\r\n";
			//ss << "t=0 0\r\n";
			//ss << "m=audio "<< sdp.medias[0].rtp_port << " RTP/AVP 8\r\n";
			//ss << "a=rtpmap:8 PCMA/8000\r\n";
			//ss << "a=sendrecv\r\n";
			//ss << "m=video " << sdp.medias[1].rtp_port << " RTP/AVP 96\r\n";
			//ss << "b=TIAS:2048000\r\n";
			//ss << "a=rtpmap:96 H264/90000\r\n";
			//ss << "a=fmtp:96 profile-level-id=428029; max-mbps=245760; max-fs=8192; packetization-mode=1\r\n";
			//ss << "a=rtcp-fb:* ccm fir\r\n";
			//ss << "a=sendrecv\r\n";
			//std::string s = ss.str();
			req.set_body(s);
			bool sent = con->send_message(req);
			if (!sent && log_)
			{
				log_->error("SIP call {} invite failed: send INVITE failed (connection stopped or sending queue full)",
					call_id_)->flush();
			}
			return sent;
		}

		bool sip_call::invite_rsp(const sip_message& invite,const std::string& sdp)
		{
			auto con = get_con();
			if (!con)
				return false;

			sip_address contact;
			make_contact(contact);
			sip_message rsp = ep_->create_response(invite, &contact,true);

			sip_address to = invite.to();
			to.set("tag", my_tag_);
			rsp.set_to(to);
			rsp.set_call_id(call_id_);
			rsp.set_status("200");
			rsp.set_msg("OK");
			rsp.set_body(sdp);
			rsp.set_content_type("application/sdp");
			for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
			{
				rsp.headers.add("Record-Route", *itr);
			}
			return con->send_message(rsp);
		}

		bool sip_call::bye()
		{
			auto con = get_con();
			if (!con)
				return false;

			uint32_t cseq = get_cseq();

			sip_address from, to;
			voip_uri url;
			if (direction_ == direction_t::incoming) 
			{
				url = invite_.contact().url;

				from.url = url_;
				if (!my_tag_.empty()) {
					from.set("tag", my_tag_);
				}

				to = invite_.from();
				if (!other_tag_.empty()) {
					to.set("tag", other_tag_);
				}
			}
			else
			{
				// Request-Line 用对端 Contact（远程目标），不能用代理地址，否则代理不知道转发给谁
				url = remote_target_uri();

				from.url.username = local_alias_;
				from.url.host = nat_address_;
				from.url.port = local_port_;
				if (!my_tag_.empty()) {
					from.set("tag", my_tag_);
				}

				to.url = url_;
				if (!other_tag_.empty()) {
					to.set("tag", other_tag_);
				}
			}

			sip_address contact;
			make_contact(contact);

			std::vector<sip_via> vias;
			vias.emplace_back(con->is_tcp(), nat_address_, local_port_, "", 0, endpoint::create_branch());

			sip_message req = ep_->create_request("BYE", url, cseq, from, to,&contact, vias, false);
			req.set_call_id(call_id_);
			for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
			{
				req.headers.add("Route", *itr);
			}
			std::string scseq = std::to_string(cseq);

			return con->send_message(req);
		}

		bool sip_call::cancel()
		{
			// 撤销本端未接通的 INVITE，只能用于主叫方向（被叫回 603/487）
			if (invite_branch_.empty() || invite_cseq_ == 0)
			{
				return false;
			}
			auto con = get_con();
			if (!con)
				return false;

			// RFC 3261 §9.1：Request-URI/Call-ID/From/To 与原 INVITE 一致，
			// CSeq 数字部分一致（方法为 CANCEL），顶层 Via（branch）逐字节一致
			uint32_t cseq = invite_cseq_;

			sip_address from, to;
			from.url.username = local_alias_;
			from.url.host = nat_address_;
			from.url.port = local_port_;
			if (!my_tag_.empty()) {
				from.set("tag", my_tag_);
			}
			to = invite_to_;

			std::vector<sip_via> vias;
			vias.emplace_back(con->is_tcp(), nat_address_, local_port_, "", 0, invite_branch_);

			// Request-URI 用原 INVITE 的 url_（不能用 remote_target_uri()，它已被 180/183 的 Contact 刷新；
			// CANCEL 必须与原 INVITE 一致），CANCEL 无 Contact、无正文
			sip_message req = ep_->create_request("CANCEL", url_, cseq, from, to, nullptr, vias, false);
			req.set_call_id(call_id_);

			bool ok = con->send_message(req);
			if (log_)
			{
				log_->info("SIP call {} send CANCEL (cseq={} branch={}): {}", call_id_, cseq, invite_branch_,
					ok ? "ok" : "failed")->flush();
			}
			return ok;
		}

		bool sip_call::trying(const sip_message& invite)
		{
			auto con = get_con();
			if (!con)
				return false;
			sip_message req = ep_->create_response(invite, nullptr,false);
			req.set_call_id(call_id_);
			req.set_status("100");
			req.set_msg("Trying");
			return con->send_message(req);
		}

		bool sip_call::ringing(const sip_message& invite)
		{
			auto con = get_con();
			if (!con)
				return false;

			sip_address contact;
			make_contact(contact);
			sip_message rsp = ep_->create_response(invite, &contact,true);
			my_tag_ = endpoint::create_branch();
			sip_address to = invite.to();
			to.set("tag", my_tag_);
			rsp.set_to(to);
			rsp.set_call_id(call_id_);
			rsp.set_status("180");
			rsp.set_msg("Ringing");
			for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
			{
				rsp.headers.add("Record-Route", *itr);
			}
			return con->send_message(rsp);
		}

		bool sip_call::ack(const sip_message& msg)
		{
			auto con = get_con();
			if (!con)
				return false;
			sip_address from, to;
			from.url.username = local_alias_;
			from.url.host = nat_address_;
			from.url.port = local_port_;
			if (!my_tag_.empty()) {
				from.set("tag", my_tag_);
			}
			to.url = url_;
			if (!other_tag_.empty()) {
				to.url.set("tag", other_tag_);
			}

			sip_address contact;
			make_contact(contact);

			uint32_t cseq = msg.get_cseq();
			std::vector<sip_via> vias;
			vias.emplace_back(con->is_tcp(), nat_address_, local_port_, "", 0, endpoint::create_branch());
			// 2xx 的 ACK Request-Line 用响应里的对端 Contact（远程目标）；
			// 非 2xx 的 ACK（如 603 后）按 RFC 3261 仍用原 INVITE 的 Request-URI
			voip_uri target = url_;
			if (msg.status() == "200" && !remote_target_.host.empty())
			{
				target = remote_target_;
			}
			sip_message req = ep_->create_request("ACK", target, cseq,  from,to,&contact,vias, false);
			req.set_call_id(call_id_);
			req.set_from(msg.from());
			req.set_to(msg.to());
			for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
			{
				req.headers.add("Route", *itr);
			}

			auto self = shared_from_this();

			if (msg.status() == "200")
			{
				invoke_connected();
			}
			return con->send_message(req);
		}

		bool sip_call::options()
		{
			auto con = get_con();
			if (!con)
				return false;
			update();
			uint32_t cseq = get_cseq();

			sip_address from, to;
			voip_uri url;
			if (direction_ == direction_t::incoming)
			{
				url = invite_.contact().url;

				from.url = url_;
				if (!my_tag_.empty()) {
					from.set("tag", my_tag_);
				}

				to = invite_.from();
				if (!other_tag_.empty()) {
					to.set("tag", other_tag_);
				}
			}
			else
			{
				// Request-Line 用对端 Contact（远程目标），不能用代理地址，否则代理不知道转发给谁
				url = remote_target_uri();

				from.url.username = local_alias_;
				from.url.host = nat_address_;
				from.url.port = local_port_;
				if (!my_tag_.empty()) {
					from.set("tag", my_tag_);
				}

				to.url = url_;
				if (!other_tag_.empty()) {
					to.set("tag", other_tag_);
				}
			}

			sip_address contact;
			make_contact(contact);

			std::vector<sip_via> vias;
			vias.emplace_back(con->is_tcp(), nat_address_, local_port_, "", 0, endpoint::create_branch());

			sip_message req = ep_->create_request("OPTIONS", url, cseq, from, to, &contact,vias, true);
			req.set_call_id(call_id_);
			// OPTIONS 与 ACK/BYE 一致填充 Route（Record-Route 路由集），否则代理可能不转发
			for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
			{
				req.headers.add("Route", *itr);
			}
			return con->send_message(req);
		}

		voip_uri sip_call::remote_target_uri()const
		{
			// 对端 Contact（远程目标）尚未建立时回落到原请求 URI
			if (!remote_target_.host.empty())
			{
				return remote_target_;
			}
			return url_;
		}

		call::dtmf_method_t sip_call::dtmf_method()
		{
			// 对端 SDP 协商了 telephone-event 走 RFC 4733，否则退回 SIP INFO
			auto method = call::dtmf_method();
			return method == dtmf_method_t::rfc4733 ? method : dtmf_method_t::signaling;
		}

		bool sip_call::send_dtmf_signaling(char digit, int duration_ms)
		{
			// 与 parse_info_dtmf 对应：application/dtmf-relay，"Signal=5\r\nDuration=160\r\n"
			std::string body = std::string("Signal=") + digit + "\r\nDuration=" + std::to_string(duration_ms) + "\r\n";
			return info("application/dtmf-relay", body);
		}

		bool sip_call::info(const std::string& content_type, const std::string& body)
		{
			auto con = get_con();
			if (!con)
				return false;

			uint32_t cseq = get_cseq();

			// 对话内请求，From/To/请求地址与 bye() 一致
			sip_address from, to;
			voip_uri url;
			if (direction_ == direction_t::incoming)
			{
				url = invite_.contact().url;

				from.url = url_;
				if (!my_tag_.empty()) {
					from.set("tag", my_tag_);
				}

				to = invite_.from();
				if (!other_tag_.empty()) {
					to.set("tag", other_tag_);
				}
			}
			else
			{
				// Request-Line 用对端 Contact（远程目标），不能用代理地址，否则代理不知道转发给谁
				url = remote_target_uri();

				from.url.username = local_alias_;
				from.url.host = nat_address_;
				from.url.port = local_port_;
				if (!my_tag_.empty()) {
					from.set("tag", my_tag_);
				}

				to.url = url_;
				if (!other_tag_.empty()) {
					to.set("tag", other_tag_);
				}
			}

			sip_address contact;
			make_contact(contact);

			std::vector<sip_via> vias;
			vias.emplace_back(con->is_tcp(), nat_address_, local_port_, "", 0, endpoint::create_branch());

			sip_message req = ep_->create_request("INFO", url, cseq, from, to, &contact, vias, false);
			req.set_call_id(call_id_);
			for (auto itr = record_route_.begin(); itr != record_route_.end(); itr++)
			{
				req.headers.add("Route", *itr);
			}
			req.set_content_type(content_type);
			req.set_body(body);
			return con->send_message(req);
		}

		void sip_call::make_contact(sip_address& contact)
		{
			auto con = get_con();
			if (direction_ == direction_t::outgoing)
			{
				contact.url.username = local_alias_;
				contact.url.host = nat_address_;
				contact.url.port = local_port_;
				if (con)
				{
					std::string ip;
					con->local_address(ip, contact.url.port);
				}
			}
			else
			{
				contact.url = url_;
				contact.display = local_alias_;
			}
			if (con && con->is_tcp()) {
				contact.url.add("transport", "tcp");
			}
		}

		uint32_t sip_call::get_cseq()
		{
			uint32_t cseq = 0;
			while (cseq == 0) {
				cseq=cseq_base_.fetch_add(1);
			}
			return cseq;
		}

		void sip_call::make_call_id()
		{
			call_id_ = sys::util::random_string(32);
		}


		void sip_call::handle_timer(call_ptr call,const std::error_code& ec)
		{
			if (ec|| !active_)
				return;

			heartbeat_++;
			if (heartbeat_ >= 15)
			{
				if (got_ack) {
					options();
				}
				heartbeat_ = 0;
			}

			if (auto_keyframe_interval_ > 0)
			{
				keyframe_++;
				if (keyframe_ >= auto_keyframe_interval_) {
					require_keyframe();
					keyframe_ = 0;
				}
			}
			timer_.expires_after(std::chrono::milliseconds(1000));
			timer_.async_wait(std::bind(&sip_call::handle_timer, this, call, std::placeholders::_1));
		}

		void sip_call::handle_sipcon_close(call_ptr call, sip_connection_ptr con)
		{
			invoke_hangup(reason_code_t::hangup);
		}

		void sip_call::set_con(sip_connection_ptr con)
		{
			std::lock_guard<std::mutex> lk(con_mutex_);
			if (con)
			{
				auto self = shared_from_this();
				con->set_close_handler(std::bind(&sip_call::handle_sipcon_close, this, self, std::placeholders::_1));
			}
			con_ = con;
		}

		sip_connection_ptr sip_call::get_con()const
		{
			std::lock_guard<std::mutex> lk(con_mutex_);
			return con_;
		}

		void sip_call::clear_con()
		{
			std::lock_guard<std::mutex> lk(con_mutex_);
			if (con_)
			{
				con_->set_close_handler(nullptr);
			}
			con_.reset();
		}

		uint16_t sip_call::make_bfcp_transaction_id()
		{
			uint16_t id=bfcp_transaction_id_.fetch_add(1);
			if(id==0)
				id= bfcp_transaction_id_.fetch_add(1);
			return id;
		}

		const rtpx::sdp_media* sip_call::find_bfcp_media(const rtpx::sdp& sdp)const
		{
			for (auto& m : sdp.medias)
			{
				if (m.media_type == media_type_application && m.app_data_type == "BFCP")
				{
					return &m;
				}
			}
			return nullptr;
		}

		void sip_call::parse_bfcp_attributes(const rtpx::sdp_media& m)
		{
			for (auto& attr : m.attrs)
			{
				if (attr.key == "confid")
				{
					bfcp_conference_id_ = (uint32_t)strtoul(attr.val.c_str(), nullptr, 10);
				}
				else if (attr.key == "userid")
				{
					bfcp_remote_user_id_ = (uint16_t)strtoul(attr.val.c_str(), nullptr, 10);
				}
				else if (attr.key == "floorid")
				{
					// a=floorid:<floor-id> [mstrm:<stream-id>]，mstrm 与媒体行的 a=label 对应
					std::vector<std::string> ss = sys::string_util::split(attr.val, " ");
					if (!ss.empty())
					{
						bfcp_floor_id_ = (uint16_t)strtoul(ss[0].c_str(), nullptr, 10);
					}
					for (size_t i = 1; i < ss.size(); i++)
					{
						if (ss[i].find("mstrm:") == 0)
						{
							bfcp_mstrm_ = (uint16_t)strtoul(ss[i].substr(6).c_str(), nullptr, 10);
						}
					}
				}
			}
		}

		// 绑定本地 BFCP 端口并初始化默认参数（confid/userid/floorid）
		bool sip_call::bind_bfcp_socket()
		{
			if (bfcp_ && bfcp_->is_active())
			{
				return true;
			}
			if (bfcp_conference_id_ == 0)
			{
				bfcp_conference_id_ = sys::util::random_number<uint32_t>(1, 0xFFFFFFFE);
			}
			if (bfcp_user_id_ == 0)
			{
				bfcp_user_id_ = 1;
			}
			if (bfcp_floor_id_ == 0)
			{
				bfcp_floor_id_ = 2;
			}

			bfcp_ = std::make_shared<bfcp_client>(ep_->io_context());
			bfcp_->set_message_handler(std::bind(&sip_call::handle_bfcp_message, this,
				std::placeholders::_1, std::placeholders::_2));

			// 仅从配置的端口范围绑定（便于防火墙按范围放行）；未配置范围时直接失败，
			// 避免随机端口被防火墙拦截导致难以排查
			if (!rtp_ports_)
			{
				if (log_)
				{
					log_->error("BFCP: rtp port range not configured, cannot bind BFCP socket")->flush();
				}
				bfcp_.reset();
				return false;
			}
			// 从本会话端口池取空闲端口并预留：与媒体流同一游标、同一范围，绝不落到媒体端口上
			// （此前用 endpoint 共享的 port_range，其游标无人推进，BFCP 永远拿到首个媒体端口 51000）
			bool started = false;
			for (int i = 0; i < 16; i++)
			{
				uint16_t port = rtp_->allocate_udp_port();
				if (port == 0)
				{
					break;
				}
				if (bfcp_->start(log_, port))
				{
					started = true;
					break;
				}
				rtp_->release_port(port);
			}
			if (!started)
			{
				if (log_)
				{
					log_->error("BFCP: bind local port failed, rtp ports {}-{} exhausted", rtp_ports_->min_port(), rtp_ports_->max_port())->flush();
				}
				bfcp_.reset();
				return false;
			}
			bfcp_local_port_ = bfcp_->local_port();
			return true;
		}

		bool sip_call::start_bfcp(const rtpx::sdp& remote_sdp)
		{
			const rtpx::sdp_media* m = find_bfcp_media(remote_sdp);
			if (!m || m->rtp_port <= 0 || m->rtp_address.empty() || m->rtp_address == "0.0.0.0")
			{
				return false;
			}

			parse_bfcp_attributes(*m);

			// 缺省值兜底
			if (bfcp_conference_id_ == 0)
			{
				bfcp_conference_id_ = 1;
			}
			if (bfcp_remote_user_id_ == 0)
			{
				bfcp_remote_user_id_ = 1;
			}
			if (bfcp_floor_id_ == 0)
			{
				bfcp_floor_id_ = 1;
			}
			// 点对点场景：本端 user id 取与对端不同的值（对端未先绑定本端 socket 时）
			if (bfcp_user_id_ == 0)
			{
				bfcp_user_id_ = (bfcp_remote_user_id_ == 1) ? 2 : 1;
			}

			if (!bind_bfcp_socket())
			{
				return false;
			}

			bfcp_->set_remote(m->rtp_address, (uint16_t)m->rtp_port);
			bfcp_negotiated_ = true;

			if (log_)
			{
				log_->info("BFCP negotiated: local port={}, remote={}:{}, confid={}, userid={}, floorid={}",
					bfcp_local_port_, m->rtp_address, m->rtp_port, bfcp_conference_id_, bfcp_user_id_, bfcp_floor_id_)->flush();
			}
			return true;
		}

		void sip_call::stop_bfcp()
		{
			if (bfcp_)
			{
				bfcp_->stop();
				if (rtp_)
				{
					rtp_->release_port(bfcp_->local_port());
				}
			}
			bfcp_negotiated_ = false;
			bfcp_owned_ = false;
			bfcp_pending_ = false;
			bfcp_remote_owned_ = false;
			bfcp_remote_granted_by_us_ = false;
			bfcp_cancelled_ = false;
			bfcp_cancelled_transaction_ = 0;
			bfcp_cancelled_floor_request_id_ = 0;
			// 挂起的令牌申请作废：通话结束后上层再应答会被忽略
			clear_bfcp_pending_request();
		}

		void sip_call::handle_bfcp_message(const bfcp::message& msg, const asio::ip::udp::endpoint& ep)
		{
			switch (msg.primitive)
			{
			case bfcp::primitive::floor_request:
			{
				// 对端请求辅流令牌，我方作为 chair 决策（RFC 4582 §13.1）
				uint16_t floor_id = msg.floor_ids.empty() ? bfcp_floor_id_ : msg.floor_ids[0];
				if (bfcp_owned_)
				{
					// 我方持有令牌：拒绝（对齐 h323 持有时 ack=false，不回调）
					if (log_)
					{
						log_->info("BFCP: deny floor request from user={}, owned locally", msg.user_id)->flush();
					}
					bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, msg.transaction_id, msg.user_id,
						bfcp_remote_floor_request_id_, floor_id, bfcp::st_denied));
					return;
				}

				if (on_presentation_request)
				{
					// 上层要先决定能不能共享（如问业务平台）：先回 Pending 让对端停止重传，
					// 上层调 respond_presentation_request 后由 handle_presentation_response 发最终结果
					uint64_t request_id = 0;
					bool notify = false;
					uint16_t floor_request_id = 0;
					{
						std::lock_guard<std::mutex> lk(presentation_mutex_);
						if (bfcp_pending_req_.id == 0)
						{
							bfcp_pending_req_.id = next_presentation_request_id();
							bfcp_pending_req_.floor_request_id = (uint16_t)(sys::util::random_number<uint16_t>(1, 0xFFFE));
							notify = true;
						}
						// 对端重传或在结果出来前重新申请：沿用同一个 request_id 与 Floor Request ID，不重复通知上层
						bfcp_pending_req_.transaction_id = msg.transaction_id;
						bfcp_pending_req_.user_id = msg.user_id;
						bfcp_pending_req_.floor_id = floor_id;
						request_id = bfcp_pending_req_.id;
						floor_request_id = bfcp_pending_req_.floor_request_id;
					}
					bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, msg.transaction_id, msg.user_id,
						floor_request_id, floor_id, bfcp::st_pending));
					if (log_)
					{
						log_->info("BFCP: floor request from user={} deferred to upper layer, request_id={}, notify={}",
							msg.user_id, request_id, notify)->flush();
					}
					if (notify)
					{
						on_presentation_request(shared_from_this(), request_id);
					}
					return;
				}

				// 我方未持有、上层没有接管决策：立即授予（旧行为）
				if (bfcp_remote_floor_request_id_ == 0)
				{
					bfcp_remote_floor_request_id_ = (uint16_t)(sys::util::random_number<uint16_t>(1, 0xFFFE));
				}
				bfcp_remote_user_id_ = msg.user_id;
				bfcp_remote_owned_ = true;
				bfcp_remote_granted_by_us_ = true;
				bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, msg.transaction_id, msg.user_id,
					bfcp_remote_floor_request_id_, floor_id, bfcp::st_granted));
				if (log_)
				{
					log_->info("BFCP: grant floor to user={}, floor_request_id={}", msg.user_id, bfcp_remote_floor_request_id_)->flush();
				}
				// 对齐 h323 授予对端后的回调 (owned=false, active=true)
				on_bfcp_presentation_role_changed(false, true);
				break;
			}
			case bfcp::primitive::floor_release:
			{
				// 对端释放（RFC 4582 §13.4）：回 Released 状态
				bfcp_->send(bfcp::build_floor_request_status(bfcp_conference_id_, msg.transaction_id, msg.user_id,
					msg.floor_request_id, bfcp_floor_id_, bfcp::st_released));
				// 对端在结果出来前撤回申请：挂起的申请作废，上层随后的应答会被忽略
				if (clear_bfcp_pending_request() && log_)
				{
					log_->info("BFCP: pending floor request cancelled by release, user={}", msg.user_id)->flush();
				}
				if (bfcp_remote_owned_)
				{
					bfcp_remote_owned_ = false;
					bfcp_remote_granted_by_us_ = false;
					bfcp_remote_floor_request_id_ = 0;
					on_bfcp_presentation_role_changed(false, false);
				}
				break;
			}
			case bfcp::primitive::floor_request_status:
			{
				// 对端对我方请求/释放的响应
				uint8_t status = msg.overall_status != 0 ? msg.overall_status : msg.status;
				bool is_response = (msg.transaction_id == bfcp_pending_transaction_ && bfcp_pending_transaction_ != 0);
				bool is_notify = (msg.transaction_id == 0);

				// 我方已撤销的申请迟到的应答/通知：先认出来单独处理，不能当成当前申请的结果
				if (handle_cancelled_floor_request_status(msg, status))
				{
					break;
				}

				if (bfcp_pending_ && (is_response || is_notify))
				{
					bfcp_floor_request_id_ = msg.floor_request_id;
					if (status == bfcp::st_granted)
					{
						// 令牌授予成功（对齐 h323 presentationTokenResponse(ack) + 通道打开）
						bfcp_owned_ = true;
						bfcp_pending_ = false;
						bfcp_pending_transaction_ = 0;
						if (log_)
						{
							log_->info("BFCP: floor granted, floor_request_id={}", bfcp_floor_request_id_)->flush();
						}
						on_bfcp_presentation_role_changed(true, true);
					}
					else if (status == bfcp::st_denied)
					{
						bfcp_owned_ = false;
						bfcp_pending_ = false;
						bfcp_pending_transaction_ = 0;
						if (log_)
						{
							log_->info("BFCP: floor denied")->flush();
						}
						on_bfcp_presentation_role_changed(false, false);
					}
					else if (status == bfcp::st_released || status == bfcp::st_cancelled)
					{
						// FloorRelease 的响应，本地状态已在发送时清理
						bfcp_pending_ = false;
						bfcp_pending_transaction_ = 0;
						bfcp_floor_request_id_ = 0;
					}
					else if (log_)
					{
						log_->debug("BFCP: floor request status={}, floor_request_id={}", (int)status, msg.floor_request_id)->flush();
					}
				}
				else if (is_notify && status == bfcp::st_revoked)
				{
					// 对端作为 chair 收回我方令牌（server-initiated）
					if (bfcp_owned_)
					{
						bfcp_owned_ = false;
						bfcp_floor_request_id_ = 0;
						on_bfcp_presentation_role_changed(false, false);
					}
				}
				else if (is_notify && status == bfcp::st_granted && !bfcp_owned_ && !bfcp_remote_owned_
					&& msg.beneficiary_id > 0 && msg.beneficiary_id == bfcp_remote_user_id_)
				{
					// 非应答的授予通知：部分对端 chair 本地抓流时只发 FloorRequestStatus 通知
					// （无对应请求事务），持有者须明确是对端用户才认定为对端持有
					bfcp_remote_owned_ = true;
					if (msg.floor_request_id > 0)
					{
						bfcp_remote_floor_request_id_ = msg.floor_request_id;
					}
					if (log_)
					{
						log_->info("BFCP: remote owns floor (notify), user={}", msg.beneficiary_id)->flush();
					}
					on_bfcp_presentation_role_changed(false, true);
				}
				break;
			}
			case bfcp::primitive::floor_status:
			{
				// 对端作为 floor control server 时，本地抓取/释放辅流不经过 FloorRequest，
				// 仅以 FloorStatus（RFC 4582 §9.10）推送楼层状态，需据此同步"对端持有"状态
				uint8_t status = msg.overall_status != 0 ? msg.overall_status : msg.status;
				// 持有者优先取 BENEFICIARY-ID；缺失时视为对端（我方请求的授予走 FloorRequestStatus 应答）
				bool held_by_remote = (msg.beneficiary_id == 0 || msg.beneficiary_id != bfcp_user_id_);
				if (status == bfcp::st_granted && held_by_remote && !bfcp_owned_ && !bfcp_remote_owned_)
				{
					bfcp_remote_owned_ = true;
					if (msg.beneficiary_id > 0)
					{
						bfcp_remote_user_id_ = msg.beneficiary_id;
					}
					if (msg.floor_request_id > 0)
					{
						bfcp_remote_floor_request_id_ = msg.floor_request_id;
					}
					if (log_)
					{
						log_->info("BFCP: floor status granted to remote, user={}, floor_request_id={}",
							bfcp_remote_user_id_, bfcp_remote_floor_request_id_)->flush();
					}
					// 对齐 h323 对端获取令牌后的回调 (owned=false, active=true)
					on_bfcp_presentation_role_changed(false, true);
				}
				else if (bfcp_remote_owned_ && (status == bfcp::st_released || status == bfcp::st_revoked
					|| status == bfcp::st_denied || status == bfcp::st_cancelled))
				{
					bfcp_remote_owned_ = false;
					bfcp_remote_granted_by_us_ = false;
					bfcp_remote_floor_request_id_ = 0;
					if (log_)
					{
						log_->info("BFCP: floor status released by remote, status={}", (int)status)->flush();
					}
					// 对齐 h323 对端释放令牌后的回调 (owned=false, active=false)
					on_bfcp_presentation_role_changed(false, false);
				}
				break;
			}
			case bfcp::primitive::hello_ack:
			case bfcp::primitive::hello:
			case bfcp::primitive::chair_action_ack:
			case bfcp::primitive::error:
			default:
				// Hello 已由 bfcp_client 自动应答；其余暂不处理
				break;
			}
		}

	}
}

