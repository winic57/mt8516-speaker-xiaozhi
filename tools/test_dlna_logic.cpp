// test_dlna_logic.cpp —— DLNA 纯逻辑单元测试（PC 上跑，不需要设备）
//
// 为什么只测这两块：XML 解析与 URL 提取是 2026-12-13 两次真事故的现场
//   （正则把 <s:Envelope> 当成参数 → CurrentURI 恒空 → 7 次投放 6 次 402；
//    命名空间 http://purl.org/... 被当成音频地址）；
// 这两块是纯逻辑，能在 PC 上跑就绝不等到设备上才发现。
//
// 构建与运行（本机 zig 默认目标是 x86_64-windows-gnu）：
//   zig c++ -std=c++17 -O1 -I src \
//       tools/test_dlna_logic.cpp src/dlna_util.cpp src/dlna_xml.cpp \
//       -o build/test_dlna_logic.exe && ./build/test_dlna_logic.exe
#include <cstdio>
#include <string>
#include <vector>

#include "dlna_util.h"
#include "dlna_xml.h"

namespace {

int g_pass = 0;
int g_fail = 0;

void chk(const char *name, bool ok, const std::string &extra = "") {
  std::printf("  %s  %s%s\n", ok ? "PASS" : "FAIL", name,
              extra.empty() ? "" : ("   " + extra).c_str());
  ok ? ++g_pass : ++g_fail;
}

void eq(const char *name, const std::string &got, const std::string &want) {
  chk(name, got == want, got == want ? "" : ("got=[" + got + "] want=[" + want + "]"));
}

void eqi(const char *name, long long got, long long want) {
  chk(name, got == want,
      got == want ? "" : ("got=" + std::to_string(got) + " want=" + std::to_string(want)));
}

// 复现 dlna_soap::parse_request 的选择逻辑，用来断言"Envelope 不会被当成参数"
struct Parsed {
  std::string action;
  std::vector<std::pair<std::string, std::string>> args;
};

Parsed parse_soap(const std::string &body) {
  Parsed p;
  const std::vector<dlna_xml::Node> nodes = dlna_xml::scan(body);
  int body_idx = -1;
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i].name == "body") { body_idx = static_cast<int>(i); break; }
  }
  if (body_idx < 0) return p;
  int act = -1;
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
  if (act >= 0) {
    p.action = nodes[static_cast<size_t>(act)].raw;
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (nodes[i].parent == act && nodes[i].children == 0) {
        p.args.push_back({nodes[i].name, dlna_util::trim(nodes[i].text)});
      }
    }
  }
  return p;
}

std::string arg_of(const Parsed &p, const char *k) {
  for (const auto &kv : p.args) {
    if (kv.first == k) return kv.second;
  }
  return std::string();
}

const char *kSoap =
    "<?xml version=\"1.0\"?>"
    "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
    "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
    "<s:Body>"
    "<u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
    "<InstanceID>0</InstanceID>"
    "<CurrentURI>http://cdn.example/a.mp3?x=1&amp;y=2</CurrentURI>"
    "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;A&lt;/dc:title&gt;"
    "&lt;/item&gt;&lt;/DIDL-Lite&gt;</CurrentURIMetaData>"
    "</u:SetAVTransportURI>"
    "</s:Body></s:Envelope>";

void test_soap() {
  std::printf("[SOAP 请求解析]\n");
  const Parsed p = parse_soap(kSoap);
  eq("action 名 = SetAVTransportURI", p.action, "SetAVTransportURI");
  eqi("参数个数 = 3", static_cast<long long>(p.args.size()), 3);
  eq("InstanceID = 0", arg_of(p, "instanceid"), "0");
  // ★ 事故 ① 的回归：URL 里的 &amp; 要被还原成 &，且不能把 Envelope 当参数
  eq("CurrentURI 实体已还原", arg_of(p, "currenturi"),
     "http://cdn.example/a.mp3?x=1&y=2");
  eq("metadata 已反转义一层", arg_of(p, "currenturimetadata").substr(0, 10),
     "<DIDL-Lite");

  // 参数是空串（有的 App 就这么发）——必须仍然"取到"这个键，值空
  const Parsed p2 = parse_soap(
      "<s:Envelope><s:Body><u:SetAVTransportURI xmlns:u=\"x\">"
      "<InstanceID>0</InstanceID><CurrentURI></CurrentURI>"
      "</u:SetAVTransportURI></s:Body></s:Envelope>");
  eq("空 CurrentURI 的 action 仍正确", p2.action, "SetAVTransportURI");
  chk("空 CurrentURI 取到空串", arg_of(p2, "currenturi").empty());
}

void test_didl() {
  std::printf("[DIDL 解析]\n");
  const std::string didl =
      "<DIDL-Lite xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
      "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\" "
      "xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\">"
      "<item id=\"1\"><dc:title>&#26228;天</dc:title>"
      "<res protocolInfo=\"http-get:*:audio/mpeg:DLNA.ORG_PN=MP3\">"
      "http://cdn.example/b.mp3</res></item></DIDL-Lite>";
  const std::vector<dlna_xml::Node> n = dlna_xml::scan(didl);
  eq("dc:title 数字实体 → 中文", dlna_xml::text_of(n, "title"), "\u6674\u5929");
  const dlna_xml::Node *res = dlna_xml::first(n, "res");
  chk("找到 res 节点", res != nullptr);
  if (res) {
    eq("res 文本是 URL", dlna_util::trim(res->text), "http://cdn.example/b.mp3");
    eq("res@protocolInfo", dlna_xml::attr_of(*res, "protocolInfo"),
       "http-get:*:audio/mpeg:DLNA.ORG_PN=MP3");
  }

  // CDATA + 注释 + 自闭合
  const std::vector<dlna_xml::Node> n2 = dlna_xml::scan(
      "<r><!-- c --><a/><b><![CDATA[x<y]]></b><?pi z?></r>");
  eq("自闭合 a 无子节点", std::to_string(dlna_xml::first(n2, "a") ? 0 : 1), "0");
  eq("CDATA 原样保留", dlna_xml::text_of(n2, "b"), "x<y");
  eq("根节点有 2 个子元素", std::to_string(dlna_xml::first(n2, "r")->children), "2");

  // 坏 XML：不闭合也要把已解析的取出来，不能整包丢弃
  const std::vector<dlna_xml::Node> n3 = dlna_xml::scan("<DIDL><res>http://a/c.flac</res>");
  eq("坏 XML 仍能取 res", dlna_xml::text_of(n3, "res"), "http://a/c.flac");
}

void test_url() {
  std::printf("[URL 提取（三层兜底）]\n");
  // ★ 事故 ② 的回归：只有命名空间时必须返回空，绝不能返回 purl.org
  eq("只有命名空间 → 空", dlna_util::first_http_url(
      "<DIDL-Lite xmlns:dc=\"http://purl.org/dc/elements/1.1/\"></DIDL-Lite>"), "");

  eq("命名空间 + 音频链接 → 音频",
     dlna_util::first_http_url(
         "<DIDL xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
         "<res>http://cdn/d.mp3</res></DIDL>"),
     "http://cdn/d.mp3");

  eq("图片与音频并存 → 优先音频",
     dlna_util::first_http_url(
         "<x xmlns=\"urn:y\"><a>http://img/e.jpg</a><b>http://cdn/e.flac</b></x>"),
     "http://cdn/e.flac");

  eq("无后缀链接 → 原样返回",
     dlna_util::first_http_url("<x>http://cdn/stream?id=9</x>"),
     "http://cdn/stream?id=9");

  chk("strip_xmlns 后不含 purl.org",
      dlna_util::strip_xmlns(
          "<a xmlns:dc=\"http://purl.org/dc/elements/1.1/\">z</a>")
              .find("purl.org") == std::string::npos);

  chk("is_audio_url(.mp3?x=1)", dlna_util::is_audio_url("http://a/b.mp3?x=1"));
  chk("is_audio_url(.jpg)=false", !dlna_util::is_audio_url("http://a/b.jpg"));
}

void test_time() {
  std::printf("[时间格式]\n");
  eq("fmt_hms(0)", dlna_util::fmt_hms(0), "00:00:00");
  eq("fmt_hms(3661000)", dlna_util::fmt_hms(3661000), "01:01:01");
  eq("fmt_hms(59000)", dlna_util::fmt_hms(59000), "00:00:59");
  eqi("parse_hms(01:01:01)", dlna_util::parse_hms("01:01:01"), 3661000);
  eqi("parse_hms(1:02) 省小时", dlna_util::parse_hms("1:02"), 62000);
  eqi("parse_hms(00:01:00.500)", dlna_util::parse_hms("00:01:00.500"), 60000);
  eqi("parse_hms(abc) = -1", dlna_util::parse_hms("abc"), -1);
  eqi("parse_hms(空) = -1", dlna_util::parse_hms(""), -1);
}

void test_escape() {
  std::printf("[转义]\n");
  eq("escape", dlna_util::xml_escape("a&b<c>d\"e'f"), "a&amp;b&lt;c&gt;d&quot;e&apos;f");
  eq("往返", dlna_util::xml_unescape(dlna_util::xml_escape("A&B<C>\"D\"")),
     "A&B<C>\"D\"");
  eq("十六进制实体", dlna_util::xml_unescape("&#x6674;"), "\u6674");
  eq("无名实体原样", dlna_util::xml_unescape("&nope;"), "&nope;");
  eq("孤立 & 原样", dlna_util::xml_unescape("a&b"), "a&b");
}

}  // namespace

int main() {
  test_soap();
  test_didl();
  test_url();
  test_time();
  test_escape();
  std::printf("\n结果: %d 通过 / %d 失败\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
