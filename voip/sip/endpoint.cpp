#include "endpoint.h"
#include <sys2/util.h>
#include <sys2/string_util.h>
#include <sip/challenge.h>
#include <sip/credentials.h>

namespace voip
{
	namespace sip
	{
		endpoint::endpoint(asio::io_context& ioc)
			:ioc_(ioc)
			,timer_(ioc)
		{
		}

		endpoint::~endpoint()
		{
		}

		std::string endpoint::local_alias()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return alias_;
		}

		void endpoint::set_local_alias(const std::string& alias)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			alias_ = alias;
		}

		void endpoint::set_realm(const std::string& realm)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			realm_ = realm;
		}

		std::string endpoint::realm()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return realm_;
		}

		void endpoint::set_nat_address(const std::string& nat_address)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			nat_address_ = nat_address;
		}

		const std::string& endpoint::nat_address()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return nat_address_;
		}

		void endpoint::set_user_agent(const std::string& user_agent)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			user_agent_ = user_agent;
		}

		const std::string& endpoint::user_agent()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return user_agent_;
		}




		void endpoint::set_rtp_ports(rtpx::port_range_ptr ports)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			rtp_ports_ = ports;
		}

		rtpx::port_range_ptr endpoint::rtp_ports()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return rtp_ports_;
		}


		void endpoint::set_max_bitrate(int v)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			max_bitrate_ = v;
		}

		int endpoint::max_bitrate()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return max_bitrate_;
		}


		bool endpoint::start(const std::string& addr, int port)
		{
			if (active_)
				return false;
			active_ = true;

			auto self = shared_from_this();
			server_ = std::make_shared<sip_server>(ioc_);
			server_->set_message_handler(std::bind(&endpoint::handle_message, this, self,std::placeholders::_1,std::placeholders::_2, std::placeholders::_3));
			server_->set_close_con_handler(std::bind(&endpoint::handle_close, this, self, std::placeholders::_1, std::placeholders::_2));
			server_->set_check_remote_endpoint_handler(std::bind(&endpoint::handle_check_remote_endpoint, this, self, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
			server_->set_logger(log_);
			if (!server_->start(addr,port))
			{
				if (log_)
				{
					log_->error("SIP listen failed on port {}", port_)->flush();
				}
				stop();
				return false;
			}
			port_ = port;
			timer_.expires_after(std::chrono::seconds(30));
			timer_.async_wait(std::bind(&endpoint::handle_timer,this,self,std::placeholders::_1));
			if (log_)
			{
				log_->info("SIP listen on port {}", port_)->flush();
			}
			return true;
		}

		void endpoint::stop()
		{
			active_ = false;
			stop_gk_client();
			if (server_) {
				server_->stop();
				server_.reset();
			}
			std::error_code ec;
			timer_.cancel(ec);
			clear_reg_endpoints();
			clear_calls();
		}

		bool endpoint::start_gk_client(const std::string& alias, const std::string& username, const std::string& password,
			const std::string& addr, int port, bool is_tcp)
		{
			auto gkclient = get_gkclient();
			if (gkclient)
				return true;

			auto self = shared_from_this();
			gkclient = std::make_shared<gk_client>(self);
			gkclient->set_alias(alias,username,password);
			gkclient->set_logger(log_);
			gkclient->set_nat_address(nat_address());
			gkclient->set_status_handler(std::bind(&endpoint::handle_gkclient_status, this,self, std::placeholders::_1, std::placeholders::_2));
			if (!gkclient->start(addr, port, is_tcp))
			{
				gkclient.reset();
				return false;
			}
			set_gkclient(gkclient);
			return true;
		}

		void endpoint::stop_gk_client()
		{
			auto gkclient = get_gkclient();
			if (gkclient)
			{
				gkclient->stop();
				gkclient.reset();
			}
			set_gkclient(nullptr);
		}


		bool endpoint::is_gk_started()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return gkclient_ != nullptr;
		}

		bool endpoint::gk_status()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			if (!gkclient_)
				return false;
			return gkclient_->status();
		}

		call_ptr endpoint::make_call(const std::string& url, const std::string& local_alias, bool tcp)
		{
			if (!active_ || !server_)
			{
				if (log_)
				{
					log_->error("SIP make call failed: endpoint not active. url={}", url)->flush();
				}
				return nullptr;
			}

			voip_uri vurl(url);
			vurl.scheme = "sip";
			auto con=server_->create_connection(vurl, tcp);
			if (!con)
			{
				if (log_)
				{
					log_->error("SIP make call failed: create connection failed. url={}", url)->flush();
				}
				return nullptr;
			}

			auto self = shared_from_this();

			std::string alias = local_alias;
			if (alias.empty()) {
				alias = this->local_alias();
			}
			std::string nat = nat_address();
			auto rtp = rtp_ports();
			auto call = std::make_shared<sip_call>(self, con, alias,"", voip::call::direction_t::outgoing, nat, port_, rtp, rtp_stun());
			call->set_on_incoming_call(std::bind(&endpoint::handle_incoming_call, this, self, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4, std::placeholders::_5, std::placeholders::_6, std::placeholders::_7));
			call->set_on_destroy(std::bind(&endpoint::handle_destroy_call, this, self, std::placeholders::_1, std::placeholders::_2));
			call->set_logger(log_);
			call->set_content_support(content_support_);
			call->set_url(vurl);
			call->set_max_bitrate(max_bitrate());
			call->make_call_id();
			set_call(call);
			return call;
		}

		call_ptr endpoint::make_reg_server_call(const std::string& alias, const std::string& local_alias)
		{
			reg_endpoint ep;
			if (!get_reg_endpoint(alias, ep))
				return nullptr;

			auto self = shared_from_this();
			std::string lalias = local_alias;
			if (lalias.empty()) {
				lalias = this->local_alias();
			}
			std::string nat = nat_address();
			auto rtp = rtp_ports();

			auto call = std::make_shared<sip_call>(self, ep.con, lalias,"", voip::call::direction_t::outgoing, nat, port_, rtp, rtp_stun());
			voip_uri vurl;
			vurl.username = alias;
			if (!ep.con->remote_address(vurl.host, vurl.port))
				return nullptr;
			call->set_logger(log_);
			call->set_content_support(content_support_);
			call->set_on_incoming_call(std::bind(&endpoint::handle_incoming_call, this, self, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4, std::placeholders::_5, std::placeholders::_6, std::placeholders::_7));
			call->set_on_destroy(std::bind(&endpoint::handle_destroy_call, this, self, std::placeholders::_1, std::placeholders::_2));
			call->set_url(vurl);
			call->set_max_bitrate(max_bitrate());
			call->make_call_id();
			call->set_gkclient(true);
			set_call(call);
			return call;
		}

		call_ptr endpoint::make_reg_client_call(const std::string& alias)
		{
			auto gkclient = get_gkclient();
			if (!gkclient)
				return nullptr;
			auto gkcon = gkclient->get_con();
			if (!gkcon)
				return nullptr;

			auto self = shared_from_this();

			std::string nat = nat_address();
			auto rtp = rtp_ports();

			auto call = std::make_shared<sip_call>(self, gkcon, gkclient->alias(),"", voip::call::direction_t::outgoing, nat, port_, rtp, rtp_stun());
			voip_uri vurl;
			vurl.username = alias;
			if (!gkcon->remote_address(vurl.host, vurl.port))
				return nullptr;
			call->set_logger(log_);
			call->set_content_support(content_support_);
			call->set_on_incoming_call(std::bind(&endpoint::handle_incoming_call, this, self, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4, std::placeholders::_5, std::placeholders::_6, std::placeholders::_7));
			call->set_on_destroy(std::bind(&endpoint::handle_destroy_call, this, self, std::placeholders::_1, std::placeholders::_2));
			call->set_url(vurl);
			call->set_max_bitrate(max_bitrate());
			call->make_call_id();
			call->set_gkclient(true);
			set_call(call);
			return call;
		}

		bool endpoint::set_reg_endpoint(const reg_endpoint& ep)
		{
			std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
			auto itr = reg_endpoints_.find(ep.alias);
			if (itr != reg_endpoints_.end())
			{
				itr->second.update();
				itr->second.con = ep.con;
				itr->second.contact = ep.contact;
				return true;
			}
			else
			{
				auto r = reg_endpoints_.insert(std::make_pair(ep.alias, ep));
				return r.second;
			}
		}


		bool endpoint::get_reg_endpoint(const std::string& name, reg_endpoint& item)
		{
			std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
			auto itr = reg_endpoints_.find(name);
			if (itr == reg_endpoints_.end())
			{
				return false;
			}
			item = itr->second;
			return true;
		}

		bool endpoint::get_reg_endpoint_by_conid(const std::string& con_id, reg_endpoint& item)
		{
			std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
			for (auto itr = reg_endpoints_.begin(); itr != reg_endpoints_.end(); itr++)
			{
				if (itr->second.con)
				{
					if (itr->second.con->id() == con_id)
					{
						item = itr->second;
						return true;
					}
				}
			}
			return false;
		}

		bool endpoint::remove_reg_endpoint(const std::string& name)
		{
			voip::sip::reg_endpoint ep;
			bool found = false;

			{
				std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
				auto itr = reg_endpoints_.find(name);
				if (itr == reg_endpoints_.end())
					return false;
				ep = itr->second;
				found = true;
				reg_endpoints_.erase(itr);
			}

			if (found)
			{
				ep.close();
			}
			return true;
		}

		void endpoint::all_reg_endpoints(std::vector<reg_endpoint>& vec)
		{
			vec.clear();
			std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
			vec.reserve(reg_endpoints_.size());
			for (auto itr = reg_endpoints_.begin(); itr != reg_endpoints_.end(); itr++)
			{
				vec.push_back(itr->second);
			}
		}

		size_t endpoint::count_reg_endpoints()
		{
			std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
			return reg_endpoints_.size();
		}

		void endpoint::clear_reg_endpoints()
		{
			std::lock_guard<std::recursive_mutex> lk(reg_endpoints_mutex_);
			reg_endpoints_.clear();
		}

		bool endpoint::set_call(std::shared_ptr<sip_call> call)
		{
			std::lock_guard<std::recursive_mutex> lk(calls_mutex_);
			calls_[call->id()] = call;
			return true;
		}

		std::shared_ptr<sip_call> endpoint::get_call(const std::string& call_id)
		{
			std::lock_guard<std::recursive_mutex> lk(calls_mutex_);
			auto itr = calls_.find(call_id);
			if (itr == calls_.end())
				return nullptr;

			return itr->second;
		}

		std::shared_ptr<sip_call> endpoint::find_call_by_connection(const std::string& con_id)
		{
			// 连接 id 只含远端地址，同对端并发呼叫的 con_id 相同、会命中多个，取第一个即返回
			std::vector<std::shared_ptr<sip_call>> calls;
			this->all_calls(calls);
			std::shared_ptr<sip_call> call;
			for (auto itr = calls.begin(); itr != calls.end(); itr++)
			{
				if ((*itr)->con_id() == con_id)
				{
					call = *itr;
					break;
				}
			}

			return call;
		}

		bool endpoint::remove_call(std::shared_ptr<sip_call> call)
		{
			std::lock_guard<std::recursive_mutex> lk(calls_mutex_);
			auto itr = calls_.find(call->id());
			if (itr == calls_.end())
				return false;
			calls_.erase(itr);
			return true;
		}

		void endpoint::all_calls(std::vector<std::shared_ptr<sip_call>>& vec)
		{
			vec.clear();
			std::lock_guard<std::recursive_mutex> lk(calls_mutex_);
			vec.reserve(calls_.size());
			for (auto itr = calls_.begin(); itr != calls_.end(); itr++)
			{
				auto ptr=std::dynamic_pointer_cast<sip_call>(itr->second);
				if (ptr) {
					vec.push_back(ptr);
				}
			}
		}

		size_t endpoint::count_calls()
		{
			std::lock_guard<std::recursive_mutex> lk(calls_mutex_);
			return calls_.size();
		}

		void endpoint::clear_calls()
		{
			std::lock_guard<std::recursive_mutex> lk(calls_mutex_);
			calls_.clear();
		}

		sip_message endpoint::create_request(const std::string& method, const voip_uri& url,
			uint32_t cseq, const sip_address& from, const sip_address& to, const sip_address* contact,
			const std::vector<sip_via>& vias, bool allow)
		{
			
			sip_message req = sip_message::create_request(method, url, cseq, vias, user_agent());

			req.set_from(from);
			req.set_to(to);

			if (contact) {
				req.set_contact(*contact);
			}
			req.set_max_forwards(70);
			if (allow) {
				req.set_allow("INVITE, ACK, OPTIONS, BYE, CANCEL, SUBSCRIBE, NOTIFY, REFER, MESSAGE, INFO, PING, PRACK, UPDATE");
			}
			return req;
		}

		sip_message endpoint::create_response(const sip_message& request, const sip_address* contact, bool allow)
		{
			sip_message rsp = sip_message::create_response(request);
			if (contact)
			{
				rsp.set_contact(*contact);
			}
			if (allow) {
				rsp.set_allow("INVITE,ACK,OPTIONS,BYE,CANCEL,SUBSCRIBE,NOTIFY,REFER,MESSAGE,INFO,PING,PRACK");
			}
			return rsp;
		}

		std::string endpoint::create_branch()
		{
			uint64_t n = sys::util::random_number<uint64_t>(1000000000, 9999999999);
			return "z9hG4bK6" + std::to_string(n);
		}
		std::string endpoint::create_tag()
		{
			uint64_t n = sys::util::random_number<uint64_t>(1000000000, 9999999999);
			return std::to_string(n);
		}

		void endpoint::set_gkclient(std::shared_ptr<gk_client> gkclient)
		{
			std::unique_lock<std::shared_mutex> lk(mutex_);
			gkclient_ = gkclient;
		}

		std::shared_ptr<gk_client> endpoint::get_gkclient()const
		{
			std::shared_lock<std::shared_mutex> lk(mutex_);
			return gkclient_;
		}


		void endpoint::handle_gkclient_status(endpoint_ptr ep, gk_client_ptr gkc, bool status)
		{
			if (on_gk_status)
			{
				auto self = shared_from_this();
				on_gk_status(self,status);
			}
		}

		void endpoint::handle_destroy_call(endpoint_ptr self, call_ptr call, call::reason_code_t reason)
		{
			auto p = std::dynamic_pointer_cast<sip_call>(call);
			if (p)
			{
				remove_call(p);
			}
		}

		void endpoint::handle_incoming_call(endpoint_ptr self, call_ptr call, const std::string& local_alias, const std::string& remote_alias, const std::string& called_alias,
			const std::string& remote_addr, int remote_port,bool reg)
		{
			if (on_incoming_call)
			{
				on_incoming_call(call, local_alias, remote_alias,called_alias, remote_addr, remote_port,reg);
			}
		}

		void endpoint::handle_timer(endpoint_ptr ep, const std::error_code& ec)
		{
			if (ec)
				return;


			std::vector<reg_endpoint> items;
			all_reg_endpoints(items);
			for (auto itr = items.begin(); itr != items.end(); itr++)
			{
				if (itr->is_timeout())
				{
					remove_reg_endpoint(itr->alias);
				}
			}

			std::vector<std::shared_ptr<sip_call>> items2;
			all_calls(items2);
			for (auto itr = items2.begin(); itr != items2.end(); itr++)
			{
				if ((*itr)->is_inactive())
				{
					(*itr)->invoke_hangup(call::reason_code_t::timeout);
					(*itr)->stop(call::reason_code_t::timeout);
				}
			}

			timer_.expires_after(std::chrono::seconds(30));
			timer_.async_wait(std::bind(&endpoint::handle_timer, this, ep, std::placeholders::_1));
		}

		void endpoint::handle_close(endpoint_ptr ep, sip_server_ptr svr, sip_connection_ptr con)
		{
			// 按连接对象匹配持有该连接的呼叫：连接 id 只含远端地址，同目标地址的并发呼出连接
			// id 相同，按 id 字符串匹配会误停别的呼叫。连接关闭即传输断开，共用该连接的所有
			// 呼叫（注册/GK 呼叫共用一条连接、同对端入向呼叫共用一条入向连接）都已无法收发
			// 信令，全部停止，不再留待各自 90s 不活跃超时兜底；普通呼出每呼叫独占一个连接，
			// 行为与原先只停一个一致。stop() 内部有 active_ 原子防重入，与 close_handler_
			// 等其他停止路径并发安全
			std::vector<std::shared_ptr<sip_call>> calls;
			all_calls(calls);
			for (auto itr = calls.begin(); itr != calls.end(); itr++)
			{
				if ((*itr)->get_con() == con)
				{
					(*itr)->stop(call::reason_code_t::ok);
				}
			}
		}

		bool endpoint::handle_check_remote_endpoint(endpoint_ptr ep, sip_server_ptr svr, const std::string& remote_ip, int remote_port)
		{
			if (!blacklist_)
				return true;

			return blacklist_->can_pass(remote_ip);
		}

		void endpoint::handle_message(endpoint_ptr ep, sip_server_ptr svr, sip_connection_ptr con, const sip_message& message)
		{
			if (message.match_method("REGISTER"))
			{
				on_register(con, message);
			}
			if (message.match_method("INVITE"))
			{
				on_invite(con, message);
			}
			else if (message.match_method("MESSAGE"))
			{
				on_message(con, message);
			}
			else if (message.match_method("ACK"))
			{
				on_ack(con, message);
			}
			else if (message.match_method("INFO"))
			{
				on_info(con, message);
			}
			else if (message.match_method("BYE"))
			{
				on_bye(con, message);
			}
			else if (message.match_method("CANCEL"))
			{
				on_cancel(con, message);
			}
			else if (message.match_method("OPTIONS"))
			{
				on_options(con, message);
			}
			else if (message.match_method("SIP/2.0"))
			{
				on_response(con, message);
			}
		}


		void endpoint::on_register(sip_connection_ptr con, const sip_message& message)
		{
			sip_message rsp = create_response(message, nullptr,true);
			sip_address addr;
			if (!message.from(addr))
			{
				if (!message.contact(addr))
				{
					rsp.set_status("400");
					rsp.set_msg("BadRequest");
					con->send_message(rsp);
					return;
				}
			}


			int expires = 0;
			bool has_expires = message.effective_expires(expires);
			if (has_expires&&expires == 0) //offline
			{
				reg_endpoint ep;
				if (get_reg_endpoint(addr.url.username, ep))
				{
					if (on_unreg_endpoint)
					{
						auto self = shared_from_this();
						on_unreg_endpoint(self, ep);
					}
				}
				remove_reg_endpoint(addr.url.username);
				con->send_message(rsp);
				return;
			}

			std::string auth = message.authenticate();
			if (auth.empty())
			{
				challenge chal;
				chal.realm = realm();
				chal.nonce = sys::util::random_string(16);
				chal.algorithm = "MD5";

				rsp.set_status("401");
				rsp.set_msg("Unauthorised");
				rsp.set_www_authenticate(chal.to_string());
				con->send_message(rsp);
				return;
			}

			credentials cred;
			if (!cred.parse(auth))
			{
				if (on_reg_endpoint_failed)
				{
					auto self = shared_from_this();
					on_reg_endpoint_failed(self, addr.url.username);
				}

				rsp.set_status("401");
				rsp.set_msg("Unauthorized");
				con->send_message(rsp);
				return;
			}

			reg_endpoint ep;
			if (!get_reg_endpoint(addr.url.username, ep))
			{
				bool ok = true;
				if (on_require_password)
				{
					on_require_password(voip::call_type_t::sip, addr.url.username, ok, ep.password);
				}
				if (!ok)
				{
					rsp.set_status("401");
					rsp.set_msg("Unauthorized");
					con->send_message(rsp);
					return;
				}
			}
			if (!ep.password.empty())
			{
				std::string digest = cred.digest("REGISTER", ep.password, nullptr, "");
				if (cred.response != digest)
				{
					if (on_reg_endpoint_failed)
					{
						auto self = shared_from_this();
						on_reg_endpoint_failed(self, addr.url.username);
					}
					rsp.set_status("401");
					rsp.set_msg("Unauthorized");
					con->send_message(rsp);
					return;
				}
			}
			ep.alias = addr.url.username;
			ep.contact = addr;
			ep.con = con;
			ep.update();
			set_reg_endpoint(ep);
			if (on_reg_endpoint)
			{
				auto self = shared_from_this();
				on_reg_endpoint(self, ep);
			}
			expires = 30;
			rsp.set_expires(expires);
			addr.add("expires",std::to_string(expires));
			rsp.set_contact(addr);
			con->send_message(rsp);
		}

		void endpoint::on_message(sip_connection_ptr con, const sip_message& message)
		{
			sip_message rsp = create_response(message, nullptr,false);
			con->send_message(rsp);
		}

		void endpoint::on_invite(sip_connection_ptr con, const sip_message& message)
		{
			if (blacklist_)
			{
				std::string remote_ip;
				int remote_port = 0;
				con->remote_address(remote_ip,remote_port);
				if (!blacklist_->can_pass(remote_ip))
				{
					if (log_)
					{
						log_->warn("Received SIP Invite rejected by blacklist. IP={}", remote_ip)->flush();
					}
					return;
				}
			}

			std::string call_id = message.call_id();
			auto call=get_call(call_id);
			if (call)
			{
				//re-INVITE
				call->on_re_invite(message);
				return;
			}

			auto self = shared_from_this();

			std::string alias = local_alias();
			std::string nat = nat_address();
			auto rtp = rtp_ports();
			call=std::make_shared<sip_call>(self, con, alias,"", voip::call::direction_t::incoming, nat, port_, rtp, rtp_stun());
			call->set_on_incoming_call(std::bind(&endpoint::handle_incoming_call, this, self, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4, std::placeholders::_5,std::placeholders::_6, std::placeholders::_7));
			call->set_on_destroy(std::bind(&endpoint::handle_destroy_call, this, self, std::placeholders::_1, std::placeholders::_2));
			call->set_logger(log_);
			call->set_content_support(content_support_);
			call->set_max_bitrate(max_bitrate());
			call->make_call_id();
			call->set_invite(message);
			call->set_max_bitrate(max_bitrate());

			auto gkc = get_gkclient();
			if (gkc)
			{
				auto gkcon = gkc->get_con();
				if (gkcon)
				{
					if (con->id() == gkcon->id())
					{
						call->set_gkclient(true);
					}
				}
			}

			reg_endpoint regep;
			if (this->get_reg_endpoint_by_conid(con->id(), regep))
			{
				call->set_gkclient(true);
			}

			rtpx::sdp sdp;
			if (sdp.parse(message.body))
			{
				for (auto m : sdp.medias)
				{
					if (m.media_type == media_type_audio) {
						call->set_audio_mid(m.mid);
					}
					else if (m.media_type == media_type_video) {
						call->set_video_mid(m.mid);
					}
				}
			}

			

			set_call(call);
			call->start(incoming_audio_, incoming_video_, use_rtp_address_);
		}

		void endpoint::on_ack(sip_connection_ptr con, const sip_message& message)
		{
			std::string call_id = message.call_id();
			auto call = get_call(call_id);
			if (call)
			{
				call->on_ack(message);
			}
		}

		void endpoint::on_info(sip_connection_ptr con, const sip_message& message)
		{
			std::string call_id = message.call_id();
			auto call = get_call(call_id);
			if (call)
			{
				call->on_info(message);
			}
		}

		void endpoint::on_bye(sip_connection_ptr con, const sip_message& message)
		{
			std::string call_id = message.call_id();
			auto call = get_call(call_id);
			if (call)
			{
				call->on_bye(message);
			}
		}

		void endpoint::on_cancel(sip_connection_ptr con, const sip_message& message)
		{
			// 主叫方撤销未接通的 INVITE：路由到对应呼叫处理（回 CANCEL 200 + INVITE 487 并清理设备）；
			// 找不到呼叫说明事务已不存在，按 RFC 3261 回 481
			std::string call_id = message.call_id();
			auto call = get_call(call_id);
			if (call)
			{
				call->on_cancel(message);
			}
			else
			{
				if (log_)
				{
					log_->warn("Received SIP CANCEL for unknown call: call_id={}", call_id)->flush();
				}
				auto rsp = create_response(message, nullptr, false);
				rsp.set_status("481");
				rsp.set_msg("Call/Transaction Does Not Exist");
				con->send_message(rsp);
			}
		}

		void endpoint::on_options(sip_connection_ptr con, const sip_message& message)
		{
			std::string call_id = message.call_id();
			auto call = get_call(call_id);
			if (call)
			{
				call->on_options(message);
			}
			else
			{
				auto rsp = create_response(message, nullptr, false);
				rsp.set_status("487");
				rsp.set_msg("Request Terminated");
				con->send_message(rsp);
			}
		}

		void endpoint::on_update(sip_connection_ptr con, const sip_message& message)
		{
			std::string call_id = message.call_id();
			auto call = get_call(call_id);
			if (call)
			{
				call->on_update(message);
			}
			else
			{
				auto rsp = create_response(message, nullptr, false);
				rsp.set_status("487");
				rsp.set_msg("Request Terminated");
				con->send_message(rsp);
			}
		}

		void endpoint::on_response(sip_connection_ptr con, const sip_message& message)
		{
			std::string call_id = message.call_id();

			auto call = get_call(call_id);
			if (call)
			{
				std::string status = message.status();

				if (status == "100")
				{
					call->on_trying(message);
				}
				else if (status == "180")
				{
					call->on_ringing(message);
				}
				else if (status == "603")
				{
					call->on_decline(message);
				}
				else
				{
					call->on_response(message);
				}
			}
			else
			{
				std::string method;
				uint32_t cseq = 0;
				if (message.get_cseq(cseq, method))
				{
					if (strcasecmp(method.c_str(), "REGISTER") == 0)
					{
						auto gkclient = get_gkclient();
						if (gkclient)
						{
							gkclient->on_register_rsp(con, message);
						}
					}
				}
			}


		}
	}
}


