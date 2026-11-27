# 介绍
这是一个支持SIP和H.323协议的VOIP库,支持几乎所有涉及到的功能（含 BFCP 辅流/RFC 4582，H.224 未实现）

## 使用方法
本库需要CMake编译环境，在要使用这些代码的CMakeList项目中配置
1. 设置两个变量
```
-DCXX_DEPS=/you/cxx-deps/path
-DCXX_BUILD=/you/cxx-build/path
```
2. 可选编译选项
```
无
```
3. 包含需要的子项目
```
add_subdirectory ("${CXX_DEPS}/voip" "voip")
```

4. 在你的项目中引用它
```
target_link_libraries(${PROJECT_NAME} PUBLIC
	voip
)
```
然后这些代码就会参与你的项目一起编译


## 项目依赖
- sys2
- rtpx (RTP 传输，取代已废弃的 litertp)
- opal.cmake

## 从 litertp 版本迁移说明
- `endpoint::set_rtp_ports`（H.323 还有 `set_h245_ports`）的参数类型由 `litertp::port_range_ptr` 改为 `rtpx::port_range_ptr`，接口形式不变
- RTP 收发绑定 endpoint 自己的 `asio::io_context`，无需初始化 rtpx_core

## 媒体能力集
本端支持的编解码格式由全局能力集（`rtpx::media_capabilities::global()`）描述：
- 首次创建 call 时自动注册默认能力集：PCMA/PCMU/telephone-event(101) + H264(96/420028、98/640028) + H265(100)；
- 主叫 offer 的 rtpmap 从能力集生成，被叫应答只保留对端 offer 与能力集的交集（pt 沿用对端编号）；
- 不要 H265：在创建任何 endpoint 之前调 `voip::call::set_h265_enabled(false)`，offer/answer 都只协商 H264
  （默认能力集在首次创建 call 时才注册且会先清空，所以别在那之前直接改 `media_capabilities::global()`，会被覆盖）。
- 视频码率上限（kbps）：SIP 用 `sip::endpoint::set_max_bitrate`（写进 `b=AS`/`b=CT`/fmtp `max-br`，默认 2048）；
  H.323 用 `h323::endpoint::set_video_max_bitrate`（写进 TCS 与 OLC 视频能力的 maxBitRate，0=默认 1920）。
  两者都要在呼叫建立前设置，只影响之后的呼叫。

## 辅流（BFCP）
SIP 侧辅流通过 BFCP（RFC 4582，UDP/BFCP）实现，与 H.323 侧的 H.239 接口一致：
- `call::request_presentation_role()` —— 发送 FloorRequest 请求辅流令牌
- `call::release_presentation_role()` —— 发送 FloorRelease 释放令牌
- `call::has_presentation_role()` —— 令牌持有状态
- `call::cancel_presentation_request()` —— 撤销我方在途的令牌申请（等应答超时后放弃用），复位后可重新申请；
  SIP 发 FloorRelease（带对端分配的 Floor Request ID，还没拿到时只复位本地），H.323 的 H.239 没有撤回消息、只复位本地。
  之后对端迟到的授予由库立即交还（FloorRelease / presentationTokenRelease），迟到的拒绝忽略，都不回调上层。
  不能用 `release_presentation_role()` 代替：H.323 未持有令牌时它会变成收回对端令牌
- `call::has_presentation_capability()` —— 辅流能力是否已协商可用（H.323 收到含 H.239 与兼容辅流视频的能力集 / SIP 协商出 BFCP）；
  协商完成前也返回 false。`request_presentation_role()` 同步返回 false 时可据此区分「还没有/不支持辅流」与「申请在途、已持有」
- `call::set_on_presentation_role_changed(call, owned, active)` —— 授予/拒绝/释放/收回时回调
- 辅流视频：授予后通过 `call::send_video_frame(data, size, dur, is_extend=true)` 发送（mid=extend_video）
- 主叫需开启 `sip::endpoint::set_content_support(true)`，offer 携带第二条 video（mid=extend_video，
  含 `a=content:slides` 与 `a=label:12`，RFC 4796/4574）与 `m=application UDP/BFCP *`
  （含 a=confid/userid/floorctrl 与 `a=floorid:2 mstrm:12`，mstrm 与视频行的 label 对应，RFC 4583）；
  被叫按对端 offer 自适应协商，应答回带对端的 content/label 与 floorid/mstrm
- H.323 侧对应开关为 `h323::endpoint::set_content_support(true)`：开启后 TCS 能力集附加
  extend_video 通道与 h239 控制通道；主/被叫双方都需开启才能使用辅流
- 端口规划：开启辅流后每个视频呼叫需要 7 个端口（audio/video/extend_video 三对 + BFCP 一个），
  BFCP 从 `set_rtp_ports` 的同一范围分配且绝不复用媒体端口；范围不足时辅流自动禁用
  （日志 `BFCP: bind local port failed, rtp ports ... exhausted`），建议范围 ≥ 8
- 收到对端令牌申请（BFCP FloorRequest / H.239 presentationTokenRequest）时本端作为 chair 决策：已持有令牌则直接拒绝（Denied / Reject）；
  未持有时，若上层注册了 `call::set_on_presentation_request(call, request_id)`，则暂不应答（BFCP 先回 Pending），
  交给上层决定，上层在任意线程调 `call::respond_presentation_request(request_id, accept)` 后再发最终结果
  （BFCP 以事务号 0 的 FloorRequestStatus 通知 Granted/Denied，H.239 发 presentationTokenResponse Ack/Reject）；
  库内不做超时，上层必须应答；对端撤回或通话结束时挂起的申请作废。未注册该回调时保持旧行为：立即授予
- `call::revoke_presentation_role()` —— 收回对端持有的令牌：H.323 发 RequestChannelClose 请求对端关辅流通道；
  SIP 仅当令牌是本端作为 chair 授予时发 FloorRequestStatus(Revoked)，对端自己当 chair（FloorStatus 推送）时无法收回、返回 false
- 对端 offer 中的 H.224（`m=application RTP/AVP 100`）暂不支持，按 RFC 3264 以端口 0 拒绝