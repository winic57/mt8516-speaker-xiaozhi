// dlna_soap.cpp —— UPnP AV 三个 service 的 action 实现
//
// 行为基准是 tools/dlna_dmr.py（已被 QQ音乐/网易云真机投放验证过），
// 但解析全部换成 dlna_xml::scan —— 不再用正则碰 XML（原因见 dlna_xml.h 头注释）。
//
// 一条实测出来的硬规则写在这里，别改：**SetAVTransportURI 的 CurrentURI 可能为空**
// （App 把地址只放在 CurrentURIMetaData 的 DIDL 里）。所以 URL 取三层兜底：
//   ① CurrentURI ② DIDL 的 <res> 文本 ③ 剔除 xmlns 后在正文里扫 http 地址（优先音频后缀）
// 少了第 ③ 层，7 次投放会有 6 次被判 402。
#include "dlna_soap.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "dlna_desc.h"
#include "audio_out.h"
#include "dlna_gena.h"
#include "dlna_player.h"
#include "dlna_state.h"
#include "dlna_util.h"
#include "dlna_xml.h"
#include "xz_dlna.h"
#include "xz_log.h"

namespace dlna_soap {
namespace {

constexpr const char *kAvtType = "urn:schemas-upnp-org:service:AVTransport:1";
constexpr const char *kRcType = "urn:schemas-upnp-org:service:RenderingControl:1";
constexpr const char *kCmType = "urn:schemas-upnp-org:service:ConnectionManager:1";

using Args = std::map<std::string, std::string>;
using dlna_state::Transport;

const char *err_desc(int code) {
  switch (code) {
    case 401: return "Invalid Action";
    case 402: return "Invalid Args";
    case 501: return "Action Failed";
    case 701: return "Transition not available";
    case 702: return "No contents";
    case 710: return "Seek mode not supported";
    case 711: return "Illegal seek target";
    case 712: return "Play mode not supported";
    case 714: return "Illegal MIME type";
    case 716: return "Resource not found";
    default: return "Action Failed";
  }
}

// 参数取值：名字大小写不敏感（scan 已把 key 转小写）
std::string arg(const Args &a, const char *key) {
  const auto it = a.find(dlna_util::to_lower(key ? key : ""));
  return it == a.end() ? std::string() : dlna_util::trim(it->second);
}

std::string envelope(const char *type, const std::string &action,
                     const std::string &inner) {
  std::string x = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n";
  x += "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
       "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">";
  x += "<s:Body>";
  x += "<u:" + action + "Response xmlns:u=\"" + type + "\">";
  x += inner;
  x += "</u:" + action + "Response>";
  x += "</s:Body></s:Envelope>";
  return x;
}

Result ok(const char *type, const std::string &action, const std::string &inner) {
  Result r;
  r.code = 200;
  r.body = envelope(type, action, inner);
  return r;
}

Result fail(int code) {
  Result r;
  r.code = 500;
  r.upnp_code = code;
  r.body = fault(code, err_desc(code));
  return r;
}

// ---------------------------------------------------------------- 请求解析

struct Parsed {
  std::string action;   // 原始大小写（构造响应要用 "Play" 而不是 "play"）
  Args args;
};

Parsed parse_request(const std::string &body, const std::string &hint) {
  Parsed p;
  const std::vector<dlna_xml::Node> nodes = dlna_xml::scan(body);

  int body_idx = -1;
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i].name == "body") { body_idx = static_cast<int>(i); break; }
  }
  int act = -1;
  if (body_idx >= 0) {
    // Body 的直接子元素里，优先取"有子元素"的那个 —— action 一定带参数
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (nodes[i].parent == body_idx && nodes[i].children > 0) {
        act = static_cast<int>(i);
        break;
      }
    }
    if (act < 0) {
      for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].parent == body_idx) { act = static_cast<int>(i); break; }
      }
    }
  }
  if (act >= 0) {
    p.action = nodes[static_cast<size_t>(act)].raw;
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (nodes[i].parent == act && nodes[i].children == 0) {
        p.args[nodes[i].name] = dlna_util::trim(nodes[i].text);
      }
    }
  }
  if (p.args.empty()) {
    // 结构不标准时的兜底：取所有叶子节点。宁可多认几个键，也不要回 402。
    for (const auto &n : nodes) {
      if (n.children != 0) continue;
      if (n.name == "body" || n.name == "envelope") continue;
      const std::string v = dlna_util::trim(n.text);
      if (v.empty()) continue;
      if (p.args.find(n.name) == p.args.end()) p.args[n.name] = v;
    }
  }
  // SOAPACTION 头比 body 里的元素名更权威（有的 App 用 <u:play> 小写）
  if (!hint.empty()) p.action = hint;
  return p;
}

// ---------------------------------------------------------------- DIDL

struct Didl {
  std::string title;
  std::string res_url;
  std::string protocol_info;
};

std::string normalize_meta(const std::string &m) {
  // 双重转义：整体是 &lt;DIDL-Lite ...&gt; 时再解一层
  if (m.find('<') == std::string::npos && m.find("&lt;") != std::string::npos) {
    return dlna_util::xml_unescape(m);
  }
  return m;
}

Didl parse_didl(const std::string &meta) {
  Didl d;
  const std::string m = normalize_meta(meta);
  if (m.empty() || m.find('<') == std::string::npos) return d;
  const std::vector<dlna_xml::Node> nodes = dlna_xml::scan(m);
  for (const auto &n : nodes) {
    if (n.name == "title" && d.title.empty()) {
      d.title = dlna_util::trim(n.text);
    }
  }
  for (const auto &n : nodes) {
    if (n.name != "res") continue;
    const std::string u = dlna_util::trim(n.text);
    if (u.compare(0, 4, "http") != 0) continue;
    d.res_url = u;
    d.protocol_info = dlna_xml::attr_of(n, "protocolinfo");
    break;
  }
  return d;
}

// 把 xmlns 声明整段剔掉、在文本里找 http 地址、判断音频后缀
// —— 这三个函数已移到 dlna_util（可单测、P3 嗅探复用），这里只做转调。
std::string media_url(const Args &a, const Didl &d) {
  std::string uri = arg(a, "CurrentURI");
  if (!uri.empty()) return uri;
  if (!d.res_url.empty()) return d.res_url;
  return dlna_util::first_http_url(normalize_meta(arg(a, "CurrentURIMetaData")));
}

// QPlay 2.0 的地址不是音频，是"播放列表"（设备还要配合 GetTracksInfo 等一套队列协议）。
// 我们不做 QPlay，所以看到 /qplay/ 立刻回 714，让它快速回落到 DLNA 直链 ——
// 实测 QQ音乐确实会回落，第二次投放就给直链了（方案 §5.7）。
bool is_qplay(const std::string &u) {
  return dlna_util::to_lower(u).find("/qplay") != std::string::npos;
}

std::string short_uri(const std::string &u) {
  return u.size() <= 110 ? u : (u.substr(0, 110) + "…");
}

// ---------------------------------------------------------------- AVTransport

std::string transport_actions() {
  switch (dlna_state::transport()) {
    case Transport::kPlaying: return "Stop,Pause,Seek";
    case Transport::kPaused: return "Play,Stop,Seek";
    case Transport::kStopped: return "Play,Seek";
    default: return "";
  }
}

Result avt_action(const std::string &act_lower, const std::string &act_raw,
                  const Args &a) {
  // 动作名进 debug 日志（仅 dlna_log=1 可见，见 xz_dlna::start 的 set_level）。
  // 为什么必须记：判断控制器"靠轮询还是靠事件"只有这一个依据 —— 2026-12-14 排查
  // 网易云单曲循环不重播时，info 级别完全看不到 Get* 调用，等于瞎猜。
  xz_log::debug("dlna/soap: AVT %s", act_raw.c_str());
  const Transport cur = dlna_state::transport();

  if (act_lower == "setavtransporturi" ||
      act_lower == "setnextavtransporturi") {
    const Didl didl = parse_didl(arg(a, "CurrentURIMetaData"));
    const std::string uri = media_url(a, didl);
    if (uri.empty()) {
      xz_log::warn("dlna: SetAVTransportURI 里找不到 URL（CurrentURI/DIDL 都为空）");
      return fail(402);
    }
    if (is_qplay(uri)) {
      xz_log::info("dlna: 收到 QPlay 队列地址，回 714 促其回落：%s",
                   short_uri(uri).c_str());
      return fail(714);
    }
    if (act_lower == "setnextavtransporturi") {
      // 单曲渲染器：不维护播放队列。回 200 而不是 401，
      // 是因为有的控制器先试 SetNext 再试 SetURI，报错会让它整台设备不可用。
      xz_log::info("dlna: SetNextAVTransportURI（不排队列，忽略）%s",
                   short_uri(uri).c_str());
      return ok(kAvtType, act_raw, "");
    }
    if (cur == Transport::kPlaying || cur == Transport::kPaused) {
      dlna_player::stop();               // 换歌：先把旧的停干净
    }
    dlna_state::set_media(uri, normalize_meta(arg(a, "CurrentURIMetaData")),
                          didl.title, didl.protocol_info);
    dlna_state::set_transport(Transport::kStopped);
    // 预缓冲：Play 之前就把流拉起来，手机端按播放时能立刻出声
    dlna_player::open(uri, didl.protocol_info);
    xz_log::info("dlna: 投放 [%s] %s | proto=%s", didl.title.c_str(),
                 short_uri(uri).c_str(),
                 didl.protocol_info.empty() ? "?" : didl.protocol_info.c_str());
    dlna_gena::notify_transport();
    return ok(kAvtType, act_raw, "");
  }

  if (act_lower == "gettransportinfo") {
    std::string inner;
    inner += "<CurrentTransportState>";
    inner += dlna_state::transport_name(cur);
    inner += "</CurrentTransportState>";
    // ★ 以前这里硬编码 OK，导致"音源中断"永远传不到手机（set_error 只进了 webui）。
    //   UPnP AV 规定 CurrentTransportStatus ∈ {OK, ERROR_OCCURRED}，如实报就行。
    inner += dlna_state::last_error().empty()
                 ? "<CurrentTransportStatus>OK</CurrentTransportStatus>"
                 : "<CurrentTransportStatus>ERROR_OCCURRED</CurrentTransportStatus>";
    inner += "<CurrentSpeed>1</CurrentSpeed>";
    return ok(kAvtType, act_raw, inner);
  }

  if (act_lower == "getpositioninfo") {
    const dlna_state::Snapshot s = dlna_state::snapshot();
    const std::string pos = dlna_util::fmt_hms(s.position_ms);
    std::string inner;
    inner += "<Track>";
    inner += (s.transport == Transport::kNoMedia ? "0" : "1");
    inner += "</Track>";
    inner += "<TrackDuration>" + dlna_util::fmt_hms(s.duration_ms) +
             "</TrackDuration>";
    inner += "<TrackMetaData>" + dlna_util::xml_escape(dlna_state::metadata()) +
             "</TrackMetaData>";
    inner += "<TrackURI>" + dlna_util::xml_escape(s.uri) + "</TrackURI>";
    inner += "<RelTime>" + pos + "</RelTime>";
    inner += "<AbsTime>" + pos + "</AbsTime>";
    inner += "<RelCount>2147483647</RelCount>";
    inner += "<AbsCount>2147483647</AbsCount>";
    return ok(kAvtType, act_raw, inner);
  }

  if (act_lower == "getmediainfo") {
    const dlna_state::Snapshot s = dlna_state::snapshot();
    const bool has = s.transport != Transport::kNoMedia;
    std::string inner;
    inner += "<NrTracks>";
    inner += (has ? "1" : "0");
    inner += "</NrTracks>";
    inner += "<MediaDuration>" + dlna_util::fmt_hms(s.duration_ms) +
             "</MediaDuration>";
    inner += "<CurrentURI>" + dlna_util::xml_escape(s.uri) + "</CurrentURI>";
    inner += "<CurrentURIMetaData>" +
             dlna_util::xml_escape(dlna_state::metadata()) +
             "</CurrentURIMetaData>";
    inner += "<NextURI></NextURI><NextURIMetaData></NextURIMetaData>";
    inner += "<PlayMedium>";
    inner += (has ? "NETWORK" : "NONE");
    inner += "</PlayMedium>";
    inner += "<RecordMedium>NOT_IMPLEMENTED</RecordMedium>";
    inner += "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>";
    return ok(kAvtType, act_raw, inner);
  }

  if (act_lower == "gettransportsettings") {
    return ok(kAvtType, act_raw,
              "<PlayMode>NORMAL</PlayMode>"
              "<RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>");
  }

  if (act_lower == "getcurrenttransportactions") {
    return ok(kAvtType, act_raw,
              "<Actions>" + transport_actions() + "</Actions>");
  }

  if (act_lower == "getdevicecapabilities") {
    return ok(kAvtType, act_raw,
              "<PlayMedia>NETWORK</PlayMedia>"
              "<RecMedia>NOT_IMPLEMENTED</RecMedia>"
              "<RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>");
  }

  if (act_lower == "play") {
    // 与 MCP self.audio_player.resume 共用同一实现（见 xz_dlna::play_music / start_playing）。
    // 语义保持：NO_MEDIA / 构造缺失 → 701；停止/曲终也能重放（SOAP Play 语义）。
    if (!xz_dlna::play_music("投放端")) return fail(701);
    return ok(kAvtType, act_raw, "");
  }

  if (act_lower == "pause") {
    // 与 MCP self.audio_player.pause 共用同一实现（见 xz_dlna::pause_music）。
    if (!xz_dlna::pause_music("投放端")) return fail(701);
    return ok(kAvtType, act_raw, "");
  }

  if (act_lower == "stop") {
    if (cur == Transport::kNoMedia) return fail(701);
    dlna_state::set_error("");   // 显式停止 = 用户已知情，清错误
    dlna_player::stop();
    dlna_state::set_playing(false);
    dlna_state::seek_ms(0);
    dlna_state::set_transport(Transport::kStopped);
    xz_log::info("dlna: 停止");
    dlna_gena::notify_transport();
    return ok(kAvtType, act_raw, "");
  }

  if (act_lower == "seek") {
    if (cur == Transport::kNoMedia) return fail(701);
    const std::string unit = dlna_util::to_lower(arg(a, "Unit"));
    const std::string target = arg(a, "Target");
    if (unit == "rel_time" || unit == "abs_time") {
      const int64_t ms = dlna_util::parse_hms(target);
      if (ms < 0) return fail(711);
      const int64_t dur = dlna_state::duration_ms();
      if (dur > 0 && ms > dur) return fail(711);
      // 状态是"播放中"但播放线程已经不在（曲终后没重起）：这时候拖进度必须
      // 顺手把流拉起来 —— 否则手机会认为仍在播放、不会再发 Play，
      // 结果就是"进度条在走、一点声音都没有"。
      if (cur == Transport::kPlaying && !dlna_player::active()) {
        const std::string u = dlna_state::uri();
        if (u.empty() || !dlna_player::open(u, dlna_state::snapshot().protocol_info, ms))
          return fail(711);  // 起流失败不能先把位置推进并回成功
        xz_log::info("dlna: seek → 重新起流（播放线程已退出，从 %s 开始）",
                     dlna_util::fmt_hms(ms).c_str());
      } else if (dlna_player::active()) {
        // 活跃/暂停worker必须明确确认定位成功；失败或超时不能先推进UI/状态时钟。
        if (!dlna_player::seek(ms)) return fail(711);
      }
      // STOPPED且无worker：没有音频可定位，仅记录下次Play的起点（保持原DMR语义）。
      dlna_state::seek_ms(ms);
      xz_log::info("dlna: seek → %s", dlna_util::fmt_hms(ms).c_str());
      dlna_gena::notify_transport();
      return ok(kAvtType, act_raw, "");
    }
    if (unit == "track_nr") {
      // 单曲：只有第 1 轨存在
      return target == "1" ? ok(kAvtType, act_raw, "") : fail(711);
    }
    return fail(710);
  }

  if (act_lower == "next" || act_lower == "previous") {
    return fail(711);           // 没有上一首/下一首
  }

  if (act_lower == "setplaymode") {
    const std::string mode = arg(a, "NewPlayMode");
    if (dlna_util::to_lower(mode) == "normal") return ok(kAvtType, act_raw, "");
    return fail(712);
  }

  return fail(401);
}

// ---------------------------------------------------------------- RenderingControl

Result rc_action(const std::string &act_lower, const std::string &act_raw,
                 const Args &a) {
  xz_log::debug("dlna/soap: RC %s", act_raw.c_str());
  if (act_lower == "getvolume") {
    // 返回的是**投放端自己的音量**，不是设备硬件音量：两者独立（2026-12-13 定案）。
    // 设备按键改硬件音量不会让手机滑块跳，手机拖滑块也不会把 TTS 拉小。
    return ok(kRcType, act_raw,
              "<CurrentVolume>" + std::to_string(xz_dlna::client_volume()) +
                  "</CurrentVolume>");
  }

  if (act_lower == "setvolume") {
    const std::string v = arg(a, "DesiredVolume");
    if (v.empty()) return fail(402);
    int val = std::atoi(v.c_str());
    const bool clamped = (val < 0 || val > 100);
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    // ★ 只改 Media 路的软件增益，绝不碰硬件音量（xz_volume）：
    //   手机拉音乐音量不应该把提示音/TTS 一起压小，更不能拉到家门口没声。
    //   实际音乐音量 = 硬件音量 × (val/100) × duck。
    xz_dlna::set_client_volume(val);
    xz_log::info("dlna: 投放端音量 %d%% → Media 软件增益 %.2f（硬件音量不动）", val,
                 static_cast<double>(val) / 100.0);
    if (clamped) {
      xz_log::debug("dlna: SetVolume %s 超范围，钳到 %d", v.c_str(), val);
    }
    dlna_gena::notify_volume();
    return ok(kRcType, act_raw, "");
  }

  if (act_lower == "getmute") {
    return ok(kRcType, act_raw,
              "<CurrentMute>" + std::string(dlna_state::mute() ? "1" : "0") +
                  "</CurrentMute>");
  }

  if (act_lower == "setmute") {
    const std::string m = arg(a, "DesiredMute");
    if (m.empty()) return fail(402);
    // 手机端静音只静我们这一路，不去动设备静音键那套语义
    // （xz_volume::set_mute 要求"灯全红 + 结束会话"，那是按键的语义，不能混用）
    const bool on = (m == "1" || dlna_util::to_lower(m) == "true" ||
                     dlna_util::to_lower(m) == "yes");
    dlna_state::set_mute(on);
    if (on) dlna_player::flush_output();
    dlna_gena::notify_volume();
    xz_log::info("dlna: 静音 %s", on ? "开" : "关");
    return ok(kRcType, act_raw, "");
  }

  if (act_lower == "listpresets") {
    return ok(kRcType, act_raw,
              "<CurrentPresetNameList>FactoryDefaults</CurrentPresetNameList>");
  }

  if (act_lower == "selectpreset") {
    return ok(kRcType, act_raw, "");
  }

  return fail(401);
}

// ---------------------------------------------------------------- ConnectionManager

Result cm_action(const std::string &act_lower, const std::string &act_raw,
                 const Args &a) {
  (void)a;
  if (act_lower == "getprotocolinfo") {
    std::string inner;
    // Source 必须存在但可以为空：我们是纯渲染器，没有"自己的曲库"
    inner += "<Source></Source>";
    inner += "<Sink>" + dlna_util::xml_escape(dlna_desc::sink_protocol_info()) +
             "</Sink>";
    return ok(kCmType, act_raw, inner);
  }

  if (act_lower == "getcurrentconnectionids") {
    return ok(kCmType, act_raw, "<ConnectionIDs>0</ConnectionIDs>");
  }

  if (act_lower == "getcurrentconnectioninfo") {
    const std::string id = arg(a, "ConnectionID");
    if (!id.empty() && id != "0") return fail(703);
    std::string inner;
    inner += "<RcsID>0</RcsID>";
    inner += "<AVTransportID>0</AVTransportID>";
    inner += "<ProtocolInfo></ProtocolInfo>";
    inner += "<PeerConnectionManager></PeerConnectionManager>";
    inner += "<PeerConnectionID>-1</PeerConnectionID>";
    inner += "<Direction>Input</Direction>";
    inner += "<Status>OK</Status>";
    return ok(kCmType, act_raw, inner);
  }

  return fail(401);
}

}  // namespace

std::string fault(int code, const std::string &desc) {
  std::string x = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n";
  x += "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
       "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">";
  x += "<s:Body><s:Fault>";
  x += "<faultcode>s:Client</faultcode>";
  x += "<faultstring>UPnPError</faultstring>";
  x += "<detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">";
  x += "<errorCode>" + std::to_string(code) + "</errorCode>";
  x += "<errorDescription>" + dlna_util::xml_escape(desc) +
       "</errorDescription>";
  x += "</UPnPError></detail>";
  x += "</s:Fault></s:Body></s:Envelope>";
  return x;
}

Result invoke(const std::string &service, const std::string &action_hint,
              const std::string &body, const std::string &client_ip) {
  // SOAPACTION: "urn:schemas-upnp-org:service:AVTransport:1#Play"
  std::string hint;
  if (!action_hint.empty()) {
    const size_t h = action_hint.rfind('#');
    std::string a = (h == std::string::npos) ? action_hint
                                            : action_hint.substr(h + 1);
    if (!a.empty() && a.front() == '"') a.erase(0, 1);
    if (!a.empty() && a.back() == '"') a.pop_back();
    hint = dlna_util::trim(a);
  }

  const Parsed p = parse_request(body, hint);
  if (p.action.empty()) {
    xz_log::warn("dlna: %s 请求里既没有 SOAPACTION 也没有 action 元素",
                 service.c_str());
    return fail(401);
  }
  const std::string act = dlna_util::to_lower(p.action);

  if (service == "AVTransport") {
    const Result r = avt_action(act, p.action, p.args);
    if (r.code != 200) {
      xz_log::warn("dlna: AVTransport#%s 来自 %s → UPnP %d", p.action.c_str(),
                   client_ip.c_str(), r.upnp_code);
    }
    return r;
  }
  if (service == "RenderingControl") {
    const Result r = rc_action(act, p.action, p.args);
    if (r.code != 200) {
      xz_log::warn("dlna: RenderingControl#%s 来自 %s → UPnP %d",
                   p.action.c_str(), client_ip.c_str(), r.upnp_code);
    }
    return r;
  }
  if (service == "ConnectionManager") {
    const Result r = cm_action(act, p.action, p.args);
    if (r.code != 200) {
      xz_log::warn("dlna: ConnectionManager#%s 来自 %s → UPnP %d",
                   p.action.c_str(), client_ip.c_str(), r.upnp_code);
    }
    return r;
  }
  xz_log::warn("dlna: 未知 service %s（来自 %s）", service.c_str(),
               client_ip.c_str());
  return fail(401);
}

}  // namespace dlna_soap
