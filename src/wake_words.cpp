// wake_words.cpp —— 词表加载 / 音节白名单 / 拼音匹配
//
// 音节表来源：引擎容器 wakeup.v5.0.5.0715.bin.x1 内 dict/phones.txt
// （412 行，id 0=eps、1=sil、411=speech 为特殊标记，可用音节 = id 2~410，共 409 个）
// 表外音节实测会让引擎 SIGSEGV（exit=139），所以这里是唯一的安全闸门。
#include "wake_words.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace wake_words {
namespace {

// ---- 409 个可用音节（按引擎 id 顺序）----
const char *const kSyllableBlob =
    "a ai an ang ao ba bai ban bang bao "
    "bei ben beng bi bian biao bie bin bing bo "
    "bu ca cai can cang cao ce cen ceng cha "
    "chai chan chang chao che chen cheng chi chong chou "
    "chu chuai chuan chuang chui chun chuo ci cong cou "
    "cu cuan cui cun cuo da dai dan dang dao "
    "de dei den deng di dia dian diao die ding "
    "diu dong dou du duan dui dun duo e ei "
    "en er fa fan fang fei fen feng fo fou "
    "fu ga gai gan gang gao ge gei gen geng "
    "gong gou gu gua guai guan guang gui gun guo "
    "ha hai han hang hao he hei hen heng hng "
    "hong hou hu hua huai huan huang hui hun huo "
    "ji jia jian jiang jiao jie jin jing jiong jiu "
    "juan jue jun jv ka kai kan kang kao ke "
    "ken keng kong kou ku kua kuai kuan kuang kui "
    "kun kuo la lai lan lang lao le lei leng "
    "li lia lian liang liao lie lin ling liu lo "
    "long lou lu luan lue lun luo lv ma mai "
    "man mang mao me mei men meng mi mian miao "
    "mie min ming miu mo mou mu na nai nan "
    "nang nao ne nei nen neng ng ni nian niang "
    "niao nie nin ning niu nong nou nu nuan nue "
    "nuo nv o ou pa pai pan pang pao pei "
    "pen peng pi pian piao pie pin ping po pou "
    "pu qi qia qian qiang qiao qie qin qing qiong "
    "qiu quan que qun qv ran rang rao re ren "
    "reng ri rong rou ru ruan rui run ruo sa "
    "sai san sang sao se sen seng sha shai shan "
    "shang shao she shei shen sheng shi shou shu shua "
    "shuai shuan shuang shui shun shuo si song sou su "
    "suan sui sun suo ta tai tan tang tao te "
    "tei teng ti tian tiao tie ting tong tou tu "
    "tuan tui tun tuo wa wai wan wang wei wen "
    "weng wo wu xi xia xian xiang xiao xie xin "
    "xing xiong xiu xuan xue xun xv ya yan yang "
    "yao ye yi yin ying yo yong you yu yuan "
    "yue yun za zai zan zang zao ze zei zen "
    "zeng zha zhai zhan zhang zhao zhe zhei zhen zheng "
    "zhi zhong zhou zhu zhua zhuai zhuan zhuang zhui zhun "
    "zhuo zi zong zou zu zuan zui zun zuo";

// 首次调用时展开一次（magic static，线程安全）
const std::vector<std::string> &syllables() {
  static const std::vector<std::string> v = [] {
    std::vector<std::string> t;
    const char *p = kSyllableBlob;
    std::string cur;
    while (*p) {
      if (*p == ' ') {
        if (!cur.empty()) {
          t.push_back(cur);
          cur.clear();
        }
      } else {
        cur.push_back(*p);
      }
      ++p;
    }
    if (!cur.empty()) t.push_back(cur);
    return t;
  }();
  return v;
}

std::string trim(const std::string &s) {
  size_t b = 0, e = s.size();
  auto sp = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (b < e && sp(s[b])) b++;
  while (e > b && sp(s[e - 1])) e--;
  return s.substr(b, e - b);
}

// 按分隔符切成多段，丢弃空段（用于音节切分：多个空格不算多音节）
std::vector<std::string> split(const std::string &s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == sep) {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

// 按分隔符切分，**保留空段**（用于配置行：首字段「中文名」允许留空）
std::vector<std::string> split_keep(const std::string &s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == sep) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(cur);
  return out;
}

// "tian|ting mao" → {{tian,ting},{mao}}
std::vector<std::vector<std::string>> parse_units(const std::string &py) {
  std::vector<std::vector<std::string>> out;
  for (const auto &grp : split(trim(py), ' ')) {
    auto alts = split(grp, '|');
    if (!alts.empty()) out.push_back(alts);
  }
  return out;
}

std::vector<Entry> fallback(const char *why, std::vector<std::string> *notes) {
  if (notes) notes->push_back(std::string("已回退内置默认（") + why + "）");
  return defaults();
}

}  // namespace

const std::vector<Entry> &defaults() {
  static const std::vector<Entry> v = {
      {"天猫精灵", "tian|ting mao jing|jin|jian ling|lin|ning|lian|nian", 0.45f},
      {"小智小智", "xiao zhi|zi xiao zhi|zi", 0.30f},
      {"小美小美", "xiao mei xiao mei", 0.30f},
      {"小秘书", "xiao mi shu|su", 0.25f},
      {"小管家", "xiao guan|gun jia", 0.25f},
      {"你好天猫", "ni|li hao tian|ting mao", 0.45f},
  };
  return v;
}

float thresh_for_syllables(size_t n) {
  if (n <= 3) return 0.25f;
  if (n == 4) return 0.30f;
  return 0.35f;
}

bool valid_syllable(const std::string &s) {
  if (s.empty()) return false;
  for (const auto &x : syllables())
    if (x == s) return true;
  return false;
}

bool valid_pinyin(const std::string &py, std::string *bad) {
  auto units = parse_units(py);
  if (units.empty()) {
    if (bad) *bad = "(空)";
    return false;
  }
  for (const auto &alts : units) {
    for (const auto &a : alts) {
      if (!valid_syllable(a)) {
        if (bad) *bad = a;
        return false;
      }
    }
  }
  return true;
}

std::string normalize(const std::string &py) {
  std::string out;
  for (const auto &alts : parse_units(py)) {
    if (!out.empty()) out.push_back(' ');
    out += alts.front();
  }
  return out;
}

bool phrase_match(const std::string &a, const std::string &b) {
  auto ua = parse_units(a);
  auto ub = parse_units(b);
  if (ua.empty() || ua.size() != ub.size()) return false;
  for (size_t i = 0; i < ua.size(); i++) {
    bool hit = false;
    for (const auto &x : ua[i]) {
      for (const auto &y : ub[i]) {
        if (x == y) {
          hit = true;
          break;
        }
      }
      if (hit) break;
    }
    if (!hit) return false;  // 该位置没有任何共同发音变体
  }
  return true;
}

LoadResult load(const std::string &path) {
  LoadResult r;
  FILE *f = fopen(path.c_str(), "r");
  if (!f) {
    r.file_missing = true;
    r.used_fallback = true;
    r.words = fallback("配置文件不存在", &r.notes);
    return r;
  }

  char line[512];
  int lineno = 0;
  while (fgets(line, sizeof(line), f)) {
    lineno++;
    std::string s = trim(line);
    // 去掉 UTF-8 BOM：Windows 编辑器保存常带，不去掉的话第一个词的**中文名**会带
    // \xEF\xBB\xBF，在 HA 下拉里显示成乱码。拼音不受影响，但名字难看且很难排查。
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF &&
        static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF)
      s = trim(s.substr(3));
    if (s.empty() || s[0] == '#') continue;

    auto parts = split_keep(s, ',');
    if (parts.size() != 3) {
      char buf[160];
      snprintf(buf, sizeof(buf), "第 %d 行字段数应为 3（中文名,拼音,阈值），实际 %zu，已跳过",
               lineno, parts.size());
      r.notes.push_back(buf);
      continue;
    }

    Entry e;
    e.name = trim(parts[0]);
    e.pinyin = trim(parts[1]);
    const std::string th_s = trim(parts[2]);

    if (e.pinyin.empty()) {
      char buf[128];
      snprintf(buf, sizeof(buf), "第 %d 行拼音为空，已跳过", lineno);
      r.notes.push_back(buf);
      continue;
    }

    std::string bad;
    if (!valid_pinyin(e.pinyin, &bad)) {
      char buf[256];
      snprintf(buf, sizeof(buf), "第 %d 行「%s」音节 '%s' 不在 409 表内，已跳过（写进去会让引擎崩溃）",
               lineno, e.name.empty() ? e.pinyin.c_str() : e.name.c_str(), bad.c_str());
      r.notes.push_back(buf);
      continue;
    }

    if (e.name.empty()) e.name = normalize(e.pinyin);

    // 阈值：先判"是不是合法数字"，再判范围。
    // 以前直接 atof()，"0.3o" / "abc" 会静默变成 0 → 被夹到 0.10，
    // 而告警只说"低于下限"，排查时会误以为用户把值写小了，实际是写错了格式。
    float th;
    bool numeric = !th_s.empty();
    for (char c : th_s) {
      if ((c < '0' || c > '9') && c != '.' && c != '-' && c != '+') {
        numeric = false;
        break;
      }
    }
    if (!numeric) {
      th = thresh_for_syllables(parse_units(e.pinyin).size());
      char buf[224];
      snprintf(buf, sizeof(buf), "第 %d 行「%s」阈值 \"%s\" 不是合法数字，已按音节数取默认 %.2f",
               lineno, e.name.c_str(), th_s.c_str(), th);
      r.notes.push_back(buf);
    } else {
      th = static_cast<float>(atof(th_s.c_str()));
    }

    if (th < 0.10f) {
      char buf[160];
      snprintf(buf, sizeof(buf), "第 %d 行「%s」阈值 %.2f 低于下限，已夹到 0.10", lineno,
               e.name.c_str(), th);
      r.notes.push_back(buf);
      th = 0.10f;
    } else if (th > 1.0f) {
      char buf[160];
      snprintf(buf, sizeof(buf), "第 %d 行「%s」阈值 %.2f 超过 1.0，已夹到 1.0", lineno,
               e.name.c_str(), th);
      r.notes.push_back(buf);
      th = 1.0f;
    }
    e.thresh = th;
    r.words.push_back(e);
  }
  fclose(f);

  if (r.words.empty()) {
    r.used_fallback = true;
    r.words = fallback("配置中没有任何合法唤醒词", &r.notes);
    return r;
  }

  if (r.words.size() > kMaxWords) {
    char buf[128];
    snprintf(buf, sizeof(buf), "唤醒词 %zu 个超过上限 %zu，只保留前 %zu 个", r.words.size(),
             kMaxWords, kMaxWords);
    r.notes.push_back(buf);
    r.words.resize(kMaxWords);
  }
  return r;
}

std::string render_default_file() {
  std::string s;
  s +=
      "# ══════════════════════════════════════════════════════════════════════\n"
      "#  唤醒词表 —— 属于程序本体，随版本发布；部署/升级时**整体覆盖**\n"
      "#  保证所有设备逐字节一致（出厂状态）。要自定义就自己改，升级会覆盖回出厂值。\n"
      "# ══════════════════════════════════════════════════════════════════════\n"
      "# 一行一个词，逗号分 3 段：  中文名 , 拼音 , 阈值\n"
      "#   · 中文名：只用于在 Home Assistant 下拉里显示\n"
      "#   · 拼音  ：给唤醒引擎用，规则见下\n"
      "#   · 阈值  ：越低越灵敏、误唤醒越多。不低于 0.10\n"
      "#\n"
      "# 拼音规则（写错会导致引擎崩溃，程序会在启动时拦住并跳过该行）：\n"
      "#   · 纯小写，音节之间单个空格\n"
      "#   · ü 一律写成 v（qv / lv / nv）\n"
      "#   · 同一位置多种发音用 | 紧贴音节，如 zan|zhan（覆盖口音差异）\n"
      "#   · 每个音节必须在引擎的 409 个普通话音节表内\n"
      "#\n"
      "# 阈值参考：原厂词 0.45 / 自定义 3 音节 0.25 / 4 音节 0.30 / 5 音节以上 0.35\n"
      "#\n"
      "# 改完在 Home Assistant 里点「重启语音助手」生效（或 ssh: pidof x1va | xargs kill）\n"
      "# ══════════════════════════════════════════════════════════════════════\n"
      "\n";
  for (const auto &e : defaults()) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s,%s,%.2f\n", e.name.c_str(), e.pinyin.c_str(), e.thresh);
    s += buf;
  }
  return s;
}

}  // namespace wake_words
