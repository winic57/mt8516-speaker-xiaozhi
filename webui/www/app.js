'use strict';

const $ = (id) => document.getElementById(id);

const STATE_TEXT = {
  idle: '待唤醒',
  connecting: '连接中',
  listening: '聆听中',
  speaking: '说话中',
  notifying: '播报中',
  unknown: '未知',
};

let pollTimer = null;
let dirty = false;
let changedCfgKeys = new Set();
let lastDevice = null;
let deviceMuted = false;

function setOnline(on) {
  const dot = $('dot');
  dot.classList.toggle('on', on);
  dot.classList.toggle('off', !on);
}

function setVal(id, text, cls) {
  const el = $(id);
  if (!el) return;
  el.textContent = text;
  el.className = 'v' + (id === 'tSid' ? ' small' : '') + (cls ? ' ' + cls : '');
}

async function jget(url) {
  const r = await fetch(url, { cache: 'no-store' });
  if (!r.ok) throw new Error('HTTP ' + r.status);
  return r.json();
}

async function jpost(url, body) {
  const r = await fetch(url, {
    method: 'POST',
    cache: 'no-store',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
    body: body.toString(),
  });
  return r.json();
}

function fmtUptime(s) {
  if (typeof s !== 'number' || s < 0) return '—';
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  if (h > 0) return h + ' 小时 ' + m + ' 分';
  if (m > 0) return m + ' 分 ' + (s % 60) + ' 秒';
  return s + ' 秒';
}

function renderActivation(d) {
  const box = $('activation');
  const act = d.activation || {};
  const code = act.code || d.code || '';
  const status = act.status || d.status || '';
  const bound = status === 'activated';
  if (!code || bound) {
    box.hidden = true;
    return;
  }
  box.hidden = false;
  $('actCode').textContent = code;
  $('actHint').textContent = act.message || '打开 xiaozhi.me，登录后输入上面的激活码';
}

function renderStatus(res) {
  const d = res && res.device;
  if (!res || !res.alive || !d) {
    setOnline(false);
    lastDevice = null;
    $('meta').textContent = res && res.age_ms >= 0
      ? '设备未上报（最后 ' + Math.round(res.age_ms / 1000) + ' 秒前）'
      : '设备未上报';
    ['tState', 'tVol', 'tMute', 'tNet', 'tErle', 'tReset', 'tFrames', 'tSid', 'stt', 'tts', 'tEsp', 'tAir',
     'ssState', 'ssToken']
      .forEach((id) => {
        const el = $(id);
        if (el) el.textContent = '—';
      });
    $('activation').hidden = true;
    renderOverall(null);
    renderServiceStatus(null);
    return;
  }

  setOnline(true);
  lastDevice = d;
  deviceMuted = !!d.muted;
  renderMuteButton();
  const st = d.state || 'unknown';
  $('meta').textContent =
    '在线 · 已运行 ' + fmtUptime(d.uptime_s) + ' · 会话 ' + (d.session_id || '—');

  setVal('tState', STATE_TEXT[st] || st, st === 'listening' || st === 'speaking' ? 'good' : '');
  setVal('tVol', (typeof d.volume === 'number' ? d.volume : '—') + (d.muted ? ' (静音)' : ''));
  // 音量条跟随设备实际值（用户正在拖时不覆盖）
  if (!volDragging && typeof d.volume === 'number') setVolUI(d.volume);
  setVal('tMute', d.muted ? '是' : '否', d.muted ? 'warn' : '');
  if (d.net) setVal('tNet', '已连接', 'good');
  else if (st === 'idle') setVal('tNet', '待机（按需连接）', '');
  else setVal('tNet', '连接中/断开', 'warn');

  const aec = d.aec || {};
  setVal('tErle', typeof aec.erle_db === 'number' ? aec.erle_db.toFixed(1) + ' dB' : '—');
  setVal('tReset', typeof aec.resets === 'number' ? String(aec.resets) : '—',
    typeof aec.resets === 'number' && aec.resets > 0 ? 'warn' : '');
  setVal('tFrames', typeof aec.uplink_frames === 'number' ? String(aec.uplink_frames) : '—');
  setVal('tSid', d.session_id || '—');

  $('stt').textContent = d.last_stt || '—';
  $('tts').textContent = d.last_tts || '—';

  renderSendspin(d);
  renderFusion(d);
  renderAlarms(d.alarms || []);
  renderVoiceprint(d.voiceprint || {});
  renderCalib(d.calib || {});
  renderLed(d.led || null);
  renderOverall(d);
  renderServiceStatus(d);
  renderActivation(d);
}

function renderVoiceprint(v) {
  const st = $('vpStatus');
  if (!st) return;
  if (!v.enabled) {
    st.textContent = '声纹模块未启用';
    $('vpSpeaker').textContent = '—';
    $('vpList').textContent = '';
    return;
  }
  let s = v.status || '—';
  if (v.enroll_state === 1) {
    const sec = (typeof v.progress_ms === 'number' ? v.progress_ms / 1000 : 0).toFixed(1);
    const win = (typeof v.window_ms === 'number' ? v.window_ms / 1000 : 0).toFixed(0);
    s += ' · ' + sec + '/' + win + ' 秒';
  }
  if (v.test_state === 3 || v.test_state === 4) {
    if (v.test_msg) s += ' · ' + v.test_msg;
    if (v.test_state === 3) s += '（相似度 ' + Number(v.test_score || 0).toFixed(3) + '，间隔 ' + Number(v.test_margin || 0).toFixed(3) + '）';
  }
  st.textContent = s;
  $('vpSpeaker').textContent = v.speaker || '未知';
  const box = $('vpList');
  box.textContent = '';
  const list = v.speakers || [];
  if (!list.length) {
    box.appendChild(el('p', 'note', '尚未录入任何成员。填写称呼后点“开始录入”。'));
    return;
  }
  list.forEach((sp) => {
    const row = el('div', 'row');
    const txt = el('span', null, sp.name + ' · 已采集 ' + Number(sp.seconds || 0).toFixed(1) + ' 秒');
    txt.style.flex = '1';
    const rn = el('button', null, '改名');
    rn.addEventListener('click', async () => {
      const nn = prompt('把“' + sp.name + '”改成：', sp.name);
      if (nn && nn.trim() && nn.trim() !== sp.name) await vpPost({ action: 'rename', old: sp.name, name: nn.trim() });
    });
    const del = el('button', 'danger', '删除');
    del.addEventListener('click', async () => {
      if (confirm('删除声纹成员“' + sp.name + '”？此操作不可撤销。')) await vpPost({ action: 'delete', name: sp.name });
    });
    row.appendChild(txt); row.appendChild(rn); row.appendChild(del); box.appendChild(row);
  });
}

async function vpPost(p) {
  const msg = $('vpMsg');
  try {
    const r = await jpost('/api/voiceprint', new URLSearchParams(p));
    msg.textContent = r.ok ? '已提交，状态稍后刷新' : (r.error || '失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
    return !!r.ok;
  } catch (e) {
    msg.textContent = '请求失败：' + e.message;
    msg.className = 'msg err';
    return false;
  }
}

async function vpEnrollFromUi() {
  const name = ($('vpName').value || '').trim();
  if (!name) {
    $('vpMsg').textContent = '请先填写成员姓名/称呼';
    $('vpMsg').className = 'msg err';
    $('vpName').focus();
    return;
  }
  if (await vpPost({ action: 'enroll', name })) $('vpName').value = '';
}

function renderCalib(c) {
  const st = $('calibStatus');
  if (!st) return;
  if (!c.enabled) {
    st.textContent = '未启用（设备配置 acoustic_calib=0）';
    $('calibResult').textContent = '—';
    return;
  }
  st.textContent = c.status || '—';
  const box = $('calibResult');
  if (!c.has_result) {
    box.textContent = '尚无测量结果';
    return;
  }
  const fmt = (a, n) => Array.isArray(a) ? a.map((x) => Number(x).toFixed(n)).join(' / ') : '—';
  const clips = Array.isArray(c.clip) ? c.clip.reduce((a, b) => a + Number(b || 0), 0) : 0;
  box.textContent =
    '6麦 RMS：' + fmt(c.mic_rms, 1) + '\n' +
    '相对中位数(dB)：' + fmt(c.mic_rel_db, 2) + '\n' +
    '麦间整数时延(样本)：' + fmt(c.mic_lag, 0) + '\n' +
    '削顶样本总数：' + clips + '；通道相关：' + Number(c.corr_min || 0).toFixed(3) + ' ~ ' + Number(c.corr_max || 0).toFixed(3) + '\n' +
    'ch7回采：延时 ' + c.ref_delay_samples + ' 样本（' + Number(c.ref_delay_ms || 0).toFixed(1) + ' ms），相关 ' + Number(c.ref_corr || 0).toFixed(3) + '\n' +
    '分析帧：' + c.frames + '，有效回声块：' + c.active_blocks;
}

async function startCalibration() {
  const msg = $('calibMsg');
  msg.textContent = '正在提交…';
  msg.className = 'msg';
  try {
    const r = await jpost('/api/calibrate', new URLSearchParams({ action: 'start' }));
    msg.textContent = r.ok ? '已请求，约1秒内开始；听到扫频时请保持安静' : (r.error || '请求失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
    if (r.ok) {
      setPill('ovCalibLive', '已请求…', 'pending');
      setTimeout(poll, 1200);
    }
  } catch (e) {
    msg.textContent = '请求失败：' + e.message;
    msg.className = 'msg err';
  }
}

const HA_RADIO_ENTITY = 'media_player.dingdong_mini2_00a4ab_ding_dong_mini2_zhu_yin_liang';
const CNR_CNR1_URL = 'http://ngcdn001.cnr.cn/live/zgzs/index.m3u8';

function radioFieldsToSession() {
  try {
    sessionStorage.setItem('xz_ha_url', $('haUrl').value.trim());
    sessionStorage.setItem('xz_ha_token', $('haToken').value);
    sessionStorage.setItem('xz_radio_url', $('radioUrl').value.trim());
  } catch (e) { /* 隐私模式禁用 storage 时仍可手动输入 */ }
}

async function radioPost(action) {
  const msg = $('radioMsg');
  const ha_token = $('haToken').value.trim();
  const ha_url = $('haUrl').value.trim();
  if (!ha_token) {
    msg.textContent = '请先填写 HA 长期访问令牌（仅本次标签页使用）';
    msg.className = 'msg err';
    $('haToken').focus();
    return;
  }
  radioFieldsToSession();
  const p = { action, ha_url, ha_token, entity_id: HA_RADIO_ENTITY };
  if (action === 'play') {
    p.url = $('radioUrl').value.trim();
    if (!/^https?:\/\//i.test(p.url)) {
      msg.textContent = '请填写 http:// 或 https:// 开头的电台流地址';
      msg.className = 'msg err';
      $('radioUrl').focus();
      return;
    }
  }
  msg.textContent = action === 'play' ? '正在请求 HA 播放电台…' : '正在请求 HA 停止媒体…';
  msg.className = 'msg';
  try {
    const r = await jpost('/api/radio', new URLSearchParams(p));
    msg.textContent = r.ok
      ? (action === 'play' ? 'HA 已接受点播；稍候由 HA ffmpeg 转码后送入叮咚' : 'HA 已接受停止请求')
      : (r.error || '请求失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
  } catch (e) {
    msg.textContent = '请求失败：' + e.message;
    msg.className = 'msg err';
  }
}

const ALARM_REPEAT = {
  once: '仅一次', daily: '每天', workdays: '工作日', weekends: '周末', weekend: '周末',
};
function renderAlarms(list) {
  const box = $('alarmList');
  if (!box) return;
  box.textContent = '';
  if (!list.length) {
    box.appendChild(el('p', 'note', '还没有闹钟。'));
    return;
  }
  list.forEach((a) => {
    const row = el('div', 'row');
    const desc = a.time + ' · ' + (ALARM_REPEAT[a.repeat] || a.repeat) +
      (a.date ? '（' + a.date + '）' : '') + ' · ' + a.label + (a.enabled ? '' : '（已暂停）');
    const txt = el('span', null, desc);
    txt.style.flex = '1';
    const tgl = el('button', null, a.enabled ? '暂停' : '启用');
    tgl.addEventListener('click', () => postAlarm({ action: 'toggle', id: a.id, enabled: a.enabled ? '0' : '1' }));
    const del = el('button', 'danger', '删除');
    del.addEventListener('click', () => {
      if (confirm('删除闹钟 ' + a.time + '？')) postAlarm({ action: 'delete', id: a.id });
    });
    row.appendChild(txt);
    row.appendChild(tgl);
    row.appendChild(del);
    box.appendChild(row);
  });
}

async function postAlarm(p) {
  const msg = $('alarmMsg');
  if (!msg) return false;
  try {
    const r = await jpost('/api/alarms', new URLSearchParams(p));
    msg.textContent = r.ok ? '已提交，稍后刷新' : (r.error || '失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
    return !!r.ok;
  } catch (e) {
    msg.textContent = '请求失败：' + e.message;
    msg.className = 'msg err';
    return false;
  }
}

function pad2(n) { return String(n).padStart(2, '0'); }
async function addAlarmFromUi() {
  const time = $('alarmTime').value;
  const repeat = $('alarmRepeat').value;
  const label = $('alarmLabel').value || '闹钟';
  if (!/^\d\d:\d\d$/.test(time)) {
    $('alarmMsg').textContent = '请选择时间';
    $('alarmMsg').className = 'msg err';
    return;
  }
  const p = { action: 'add', time, repeat, label };
  let rolled = '';
  if (repeat === 'once') {
    const [hh, mm] = time.split(':').map(Number);
    const now = new Date();
    const d = new Date(now.getFullYear(), now.getMonth(), now.getDate(), hh, mm, 0, 0);
    if (d <= now) {
      d.setDate(d.getDate() + 1);
      rolled = '仅一次时间已过，已自动顺延到明天 ' + time;
    }
    p.date = d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate());
  }
  if (await postAlarm(p)) {
    $('alarmLabel').value = '';
    if (rolled) {
      $('alarmMsg').textContent = rolled;
      $('alarmMsg').className = 'msg ok';
    }
  }
}

function renderFusion(d) {
  const e = $('tEsp');
  if (!e) return;
  const x = d.esphome || {};
  if (!x.configured) e.textContent = '未启用（配置 esphome=0）';
  else if (!x.running) e.textContent = '未运行 · ' + (x.reason || 'unknown');
  else {
    let s = x.connected ? 'HA 已连接' : '等待 HA 连接';
    if (x.connected) s += x.subscribed ? ' · 语音已订阅' : ' · 未订阅语音';
    s += ' · mDNS ' + (x.mdns_running ? '正常' : '异常');
    if (x.va_active) s += ' · 对话进行中';
    e.textContent = s;
  }
  const ae = $('tAir');
  const btEl = $('tBtAudio');
  const bt = d.bt_audio || {};
  if (btEl) {
    if (!bt.enabled) btEl.textContent = '未运行（配置 bt_speaker=0）';
    else if (!bt.running) btEl.textContent = bt.last_error ? ('助手未运行 · ' + bt.last_error) : '助手启动中…';
    else {
      let s = bt.playing ? 'A2DP 播放中（经统一混音）' : '等待手机连接/播放';
      if (bt.ducking) s += ' · 对话压音中';
      if (bt.buffer_ms) s += ' · 缓冲 ' + bt.buffer_ms + ' ms';
      if (bt.frames) s += ' · 有效音频 ' + (bt.frames / 44100).toFixed(1) + ' 秒';
      if (bt.restarts) s += ' · 助手重启 ' + bt.restarts + ' 次';
      if (bt.last_error) s += ' · 错误: ' + bt.last_error;
      btEl.textContent = s;
    }
  }
  if (!ae) return;
  const ap = d.airplay || {};
  if (!ap.running) { ae.textContent = '统一接收线程未运行'; return; }
  let a = ap.playing ? '统一混音播放中' : '统一接收就绪（空闲）';
  if (ap.ducking) a += ' · 对话 duck';
  a += ' · 缓冲 ' + (ap.buffer_ms || 0) + ' ms';
  if (ap.frames) a += ' · 有效音频 ' + (ap.frames / 44100).toFixed(1) + ' 秒';
  if (ap.silent_frames) a += ' · 已丢弃静音填充 ' + (ap.silent_frames / 44100).toFixed(1) + ' 秒';
  if (ap.last_error) a += ' · 错误: ' + ap.last_error;
  ae.textContent = a;
}

async function askAssistant(backend) {
  const msg = $('askMsg');
  if (!msg) return;
  msg.textContent = '请求中…';
  msg.className = 'msg';
  try {
    const r = await jpost('/api/assistant', new URLSearchParams({ backend }));
    if (r.ok) {
      msg.textContent = r.backend === 'esphome' ? '已请求 ESPHome（需 HA 已连接并订阅语音）' : '已请求小智';
      msg.className = 'msg ok';
    } else {
      msg.textContent = r.error || '请求失败';
      msg.className = 'msg err';
    }
  } catch (err) {
    msg.textContent = '请求失败：' + err.message;
    msg.className = 'msg err';
  }
}

function renderSendspin(d) {
  const stEl = $('ssState');
  const tkEl = $('ssToken');
  if (!stEl || !tkEl) return;
  const s = d.sendspin || {};
  if (!s.enabled) {
    stEl.textContent = '未启用（配置 sendspin=0）';
    tkEl.textContent = '—';
    return;
  }
  let text = s.connected ? '已连接' : (s.running ? '等待 MA 连接' : '未运行');
  if (s.connected) {
    text += s.playing ? ' · 正在播放' : ' · 空闲';
    if (s.server) text += ' · ' + s.server;
    if (typeof s.buffer_ms === 'number') text += ' · 缓冲 ' + s.buffer_ms + ' ms';
    if (s.gaps) text += ' · 断流 ' + s.gaps;
    if (s.clock_rtt_ms) text += ' · 时钟 RTT ' + s.clock_rtt_ms + ' ms';
  }
  if (s.last_error) text += ' · 错误: ' + s.last_error;
  stEl.textContent = text;
  tkEl.textContent = s.pairing_token || '—';
}

let airplayActive = false;
let airplayAutostart = false;
let airplayBusy = false;
async function refreshAirplayMode() {
  try {
    const r = await jget('/api/airplay');
    airplayActive = !!r.active;
    airplayAutostart = !!r.autostart;
    const b = $('airplayToggle');
    if (b && !airplayBusy) {
      b.textContent = airplayActive ? '关闭 AirPlay2 接收' : '开启 AirPlay2 统一混音接收';
      b.classList.toggle('danger', airplayActive);
    }
    const a = $('airplayAuto');
    if (a && !airplayBusy) a.textContent = '开机自动接收：' + (airplayAutostart ? '开' : '关');
    renderOverall(lastDevice);
  } catch (e) { /* 切换期间下次轮询重试 */ }
}
async function toggleAirplayAutostart() {
  if (airplayBusy) return;
  const next = !airplayAutostart;
  if (!confirm(next
    ? '下次开机时自动启动 AirPlay2 统一混音接收（宿主仍正常启动并保持在线）。确定开启？'
    : '关闭下次开机自动启动 AirPlay2 接收？')) return;
  airplayBusy = true;
  renderOverall(lastDevice);
  const msg = $('airplayMsg');
  try {
    const r = await jpost('/api/airplay', new URLSearchParams({ action: 'autostart', enabled: next ? '1' : '0' }));
    airplayAutostart = !!r.autostart;
    msg.textContent = r.ok ? ('开机自动接收已' + (airplayAutostart ? '开启（仅影响下次开机）' : '关闭')) : (r.error || '设置失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
  } catch (e) {
    msg.textContent = '请求失败：' + e.message; msg.className = 'msg err';
  } finally { airplayBusy = false; refreshAirplayMode(); }
}
async function toggleAirplayMode() {
  if (airplayBusy) return;
  const action = airplayActive ? 'stop' : 'start';
  if (!confirm(action === 'start'
    ? '启动 AirPlay2 接收约需 12 秒；宿主和语音保持在线，继续？'
    : '关闭 AirPlay2 接收？其他媒体与语音不受影响。')) return;
  airplayBusy = true;
  renderOverall(lastDevice);
  const msg = $('airplayMsg');
  const b = $('airplayToggle');
  b.disabled = true;
  msg.className = 'msg';
  try {
    const r = await jpost('/api/airplay', new URLSearchParams({ action }));
    msg.textContent = r.ok ? (action === 'start' ? '正在启动 AirPlay2 统一接收，约需 12 秒…' : '正在关闭 AirPlay2 接收…') : (r.error || '切换失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
    await new Promise((res) => setTimeout(res, (r.eta_s || 12) * 1000));
    await refreshAirplayMode();
    if (action === 'start') {
      msg.textContent = airplayActive ? 'AirPlay2 统一接收中：可在苹果设备选择 dingdong-airplay-00a4ab，语音保持在线' : '启动未成功，宿主/其他媒体不受影响，请查看设备日志';
    } else {
      msg.textContent = '已关闭 AirPlay2 接收；其他媒体与语音保持运行';
    }
  } catch (e) {
    msg.textContent = '请求失败：' + e.message;
    msg.className = 'msg err';
  } finally {
    airplayBusy = false;
    b.disabled = false;
    refreshAirplayMode();
  }
}

/* ---------------- 灯环待机灯效（核心 led_policy 执行/持久化） ---------------- */

const LED_EFFECT_TEXT = {
  auto: '跟随语音（待机熄灭）',
  solid: '常亮',
  breathe: '呼吸',
  spin: '旋转流光',
  rainbow: '环形彩虹',
};
let ledLoaded = false;
let ledBusy = false;

function ledHexToRgb(hex) {
  const m = /^#?([0-9a-f]{6})$/i.exec(String(hex || ''));
  if (!m) return { r: 64, g: 160, b: 255 };
  const n = parseInt(m[1], 16);
  return { r: (n >> 16) & 255, g: (n >> 8) & 255, b: n & 255 };
}

function ledRgbToHex(r, g, b) {
  const h = (v) => Math.max(0, Math.min(255, Number(v) || 0)).toString(16).padStart(2, '0');
  return '#' + h(r) + h(g) + h(b);
}

function ledSyncControls() {
  const e = $('ledEffect').value;
  $('ledColor').disabled = (e === 'auto' || e === 'rainbow');
  $('ledBrightness').disabled = (e === 'auto');
  $('ledBrightnessVal').textContent = $('ledBrightness').value + '%';
}

function renderLed(s) {
  if (!s || !$('ledStatus')) return;
  if (!ledLoaded && !ledBusy) {
    if (LED_EFFECT_TEXT[s.effect]) $('ledEffect').value = s.effect;
    $('ledColor').value = ledRgbToHex(s.r, s.g, s.b);
    $('ledBrightness').value = String(Math.max(0, Math.min(100, Number(s.brightness) || 0)));
    ledLoaded = true;
  }
  ledSyncControls();
  let text = LED_EFFECT_TEXT[s.effect] || s.effect;
  if (s.effect !== 'auto') {
    if (s.effect !== 'rainbow') text += ' · RGB ' + [s.r, s.g, s.b].join(',');
    text += ' · 亮度 ' + s.brightness + '%';
    text += s.visible ? ' · 正在灯环上显示' : ' · 当前由语音/静音状态覆盖，空闲后显示';
  }
  $('ledStatus').textContent = text;
}

function renderMuteButton() {
  const b = $('quickMute');
  if (!b) return;
  b.textContent = deviceMuted ? '取消静音' : '麦克风静音';
  b.classList.toggle('danger', !deviceMuted);
}

async function toggleMuteQuick() {
  const next = !deviceMuted;
  const msg = $('volMsg');
  try {
    const r = await jpost('/api/volume', new URLSearchParams({ mute: next ? '1' : '0' }));
    if (r.ok) {
      deviceMuted = next;
      renderMuteButton();
      if (msg) { msg.textContent = next ? '已请求静音' : '已请求取消静音'; msg.className = 'msg ok'; }
    } else if (msg) {
      msg.textContent = r.error || '静音设置失败';
      msg.className = 'msg err';
    }
  } catch (e) {
    if (msg) { msg.textContent = '请求失败：' + e.message; msg.className = 'msg err'; }
  }
}

async function loadLed() {
  try {
    const r = await jget('/api/led');
    if (r.ok) {
      ledLoaded = false;
      renderLed(r);
    }
  } catch (e) { /* 下次操作或上报重试 */ }
}

async function ledApply(effect) {
  if (ledBusy) return;
  ledBusy = true;
  const msg = $('ledMsg');
  const rgb = ledHexToRgb($('ledColor').value);
  const p = {
    effect,
    r: String(rgb.r), g: String(rgb.g), b: String(rgb.b),
    brightness: $('ledBrightness').value,
  };
  try {
    const r = await jpost('/api/led', new URLSearchParams(p));
    msg.textContent = r.ok ? '已提交，灯效约 1 秒内生效' : (r.error || '设置失败');
    msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
    if (r.ok) {
      $('ledEffect').value = effect;
      await new Promise((res) => setTimeout(res, 800));
      await loadLed();
    }
  } catch (e) {
    msg.textContent = '请求失败：' + e.message;
    msg.className = 'msg err';
  } finally {
    ledBusy = false;
  }
}

async function poll() {
  refreshAirplayMode();
  try {
    renderStatus(await jget('/api/status'));
  } catch (e) {
    setOnline(false);
    $('meta').textContent = '连不上 webui（' + e.message + '）';
  }
  updateDirtyUI();
}

/* ---------------- 音量条（实时生效，不等保存） ---------------- */

let volDragging = false;
let volTimer = null;

function setVolUI(v) {
  const r = $('volRange');
  const t = $('volVal');
  if (!r || !t) return;
  const n = Math.max(0, Math.min(100, Number(v) || 0));
  r.value = String(n);
  t.textContent = String(n);
}

function initVolume() {
  const r = $('volRange');
  const t = $('volVal');
  const msg = $('volMsg');
  if (!r) return;

  setVolUI(confVal('volume') || '50');

  const push = () => {
    const v = r.value;
    clearTimeout(volTimer);
    volTimer = setTimeout(async () => {
      try {
        const res = await jpost('/api/volume', new URLSearchParams({ volume: v }));
        if (msg) {
          msg.textContent = res && res.ok ? '' : '音量设置失败';
          msg.className = 'msg ' + (res && res.ok ? '' : 'err');
        }
      } catch (e) {
        if (msg) {
          msg.textContent = '音量设置失败';
          msg.className = 'msg err';
        }
      }
    }, 120);
  };

  r.addEventListener('input', () => {
    volDragging = true;
    t.textContent = r.value;
    dirty = true;
    push();
  });
  r.addEventListener('change', () => {
    volDragging = false;
  });
  // 松手后再解除，避免 poll 在拖动中把值改回去
  r.addEventListener('pointerup', () => { setTimeout(() => { volDragging = false; }, 400); });
}

/* ---------------- 配置 ---------------- */

// 三种使用模式 → 一组配置。页面加载时按这些 key 反查当前属于哪个模式。
// 注意：模式相关的 key 不出现在"高级设置"里，避免两处冲突。
const MODES = [
  {
    id: 'qa',
    name: '问答模式',
    tag: '推荐',
    desc: '它说话时不听，说完自动结束。最省电、最稳。回声消除仍按需自动开启。',
    // 注意：模式**不写 aec**。AEC 是系统能力（开着就按需自动跑），
    // 由模式开关会让"问答模式"顺手把它关掉 —— DLNA 放音乐时音乐直接进 STT。
    conf: { full_duplex: '0', server_aec: '0', interrupt_voice: '0', interrupt_vad: '0', vad_vendor: '0' },
  },
  {
    id: 'duplex',
    name: '全双工',
    desc: '播放中一直上传，设备消回声，服务器判断你是否插话。',
    conf: { full_duplex: '1', server_aec: '0', interrupt_voice: '0', interrupt_vad: '0', vad_vendor: '0' },
  },
  {
    id: 'interrupt',
    name: '插话模式',
    desc: '播放中不上传，听到你开口才上传，并补发你已说的前段。',
    conf: { full_duplex: '0', server_aec: '0', interrupt_voice: '1', interrupt_vad: '1', vad_vendor: '1' },
  },
];

// 模式占用的 key：高级区不再显示
const MODE_KEYS = new Set(['full_duplex', 'server_aec', 'interrupt_voice', 'interrupt_vad', 'vad_vendor']);

// 媒体投放（DLNA + Sendspin）的 key：单独一张卡片（不进高级区）
const DLNA_KEYS = new Set([
  'dlna', 'dlna_name', 'dlna_duck', 'dlna_log',
  'sendspin', 'sendspin_name', 'sendspin_gain_db', 'sendspin_sync',
]);

// 常用区的 key：高级区不再显示
const COMMON_KEYS = new Set(['volume', 'continuous', 'wake_prompt_wav', 'esphome_wake_prompt_wav', 'interrupt_frames', 'exit_words_extra']);

// 由“总体功能”开关和语音细节区接管的键，不再在原始高级参数里重复出现。
const OVERALL_KEYS = new Set(['xiaozhi', 'esphome', 'dlna', 'sendspin', 'bt_speaker', 'bt_proxy']);
const ASSISTANT_KEYS = ['xiaozhi_wake_word', 'esphome_wake_word', 'wake_key_backend', 'esphome_name', 'esphome_friendly_name', 'area'];
const ASSISTANT_KEY_SET = new Set(ASSISTANT_KEYS);
// 厂商离线模型支持的六词；Web只提供安全可选路由，任意新词需换模型/词表，不能在这里乱填。
const BUILTIN_WAKE_WORDS = ['小智小智', '天猫精灵', '小美小美', '小秘书', '小管家', '你好天猫'];
const DEFAULT_ON = new Set(['xiaozhi', 'esphome', 'dlna', 'sendspin', 'bt_speaker']);

// 完全不显示的 key（改了会坏事）
const HIDDEN = new Set([
  'webui_url',       // 与 webui 监听端口绑定，改了就收不到上报
  'vad_lib', 'vad_model', 'aec_model1', 'aec_model2',  // 模型路径
  'device_id', 'client_id',                            // 设备身份
  'exit_words',      // 内置退出词走 exit_words_extra，这个只留给手工改 conf
  'acoustic_calib',  // 校准是默认就绪的操作工具，不作为用户长期开关；按钮在总体“快捷操作”
]);

// 中文标签（只影响显示）
const LABELS = {
  server_mode: '服务器模式',
  ws_url: '服务器地址',
  ws_token: '访问令牌',
  protocol_version: '协议版本',
  prompt_guard_ms: '提示音后静默(ms，-1=自动)',
  listen_nospeech_ms: '无语音超时(ms)',
  listen_max_ms: '单次聆听上限(ms)',
  reply_wait_ms: '等待回复上限(ms)',
  listen_voice_rms: '人声能量门槛',
  interrupt_cooldown_ms: '打断冷却(ms)',
  session_single_listen_start: '会话内只发一次聆听',
  log_max_kb: '日志上限(KB)',
  mcp_expose: 'MCP 暴露级别',
  allow_reboot: '允许远程重启',
  // AEC 不再是模式的一部分：这里是"强制关"的口子（排障用）
  aec: 'AEC（自动按需；关 = 完全不加载）',
  dlna: '媒体投放（DLNA）',
  dlna_name: '手机里显示的名称',
  dlna_duck: '对话时音乐音量比例',
  dlna_log: '投放报文日志',
  sendspin: 'Sendspin 推流（Music Assistant）',
  sendspin_name: 'MA 里显示的名称',
  sendspin_gain_db: 'Sendspin 数字增益 (dB)',
  sendspin_sync: '多房间同步',
  bt_speaker: '蓝牙音箱（A2DP SINK）',
  esphome: 'ESPHome 原生 API / 语音助手（实验，仅可信内网）',
  xiaozhi_wake_word: '小智自定义唤醒词',
  esphome_wake_word: 'ESPHome/HA自定义唤醒词',
  wake_key_backend: '物理唤醒键默认后端',
  esphome_name: 'ESPHome 主机名（空=自动）',
  esphome_friendly_name: 'ESPHome 显示名（空=自动）',
  area: '设备所在区域（如 客厅/卧室/厨房）',
  rt_capture: '采集线程实时优先级（0=普通；实测可先保持0）',
  rt_encode: '上行编码线程实时优先级（设备实测60；0=普通）',
};

// 内置退出词（与 xz_config.h 保持一致，只读展示）
const BUILTIN_EXIT = ['再见', '拜拜', '晚安', '退下', '结束对话', '我要睡了'];

let cfgData = null;
let selectedMode = '';
let modeDirty = false;
let wavFiles = [];                        // prompts 目录下的 wav 文件名
let wavDir = '/data/xiaozhi/prompts';     // 由 /api/wavs 返回

async function loadWavs() {
  try {
    const r = await jget('/api/wavs');
    wavFiles = r.files || [];
    if (r.dir) wavDir = r.dir;
  } catch (e) {
    wavFiles = [];
  }
}

function confVal(key) {
  const f = (cfgData && cfgData.fields || []).find((x) => x.key === key);
  return f && f.present ? String(f.value) : '';
}

function detectMode() {
  for (const m of MODES) {
    let ok = true;
    for (const [k, v] of Object.entries(m.conf)) {
      const cur = confVal(k);
      const norm = cur === '' ? '0' : cur;
      if (norm !== v) { ok = false; break; }
    }
    if (ok) return m.id;
  }
  return '';
}

function el(tag, cls, text) {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text != null) e.textContent = text;
  return e;
}

function fieldRow(label, control) {
  const row = el('div', 'field');
  row.appendChild(el('label', null, label));
  row.appendChild(control);
  return row;
}

function numInput(name, min, max, val) {
  const i = el('input');
  i.type = 'number';
  i.name = name;
  i.min = String(min);
  i.max = String(max);
  i.value = val;
  i.addEventListener('input', () => { dirty = true; i.classList.add('changed'); });
  return i;
}

function selInput(name, options, val) {
  const s = el('select');
  s.name = name;
  options.forEach(([v, t]) => {
    const o = el('option', null, t);
    o.value = v;
    s.appendChild(o);
  });
  if (val !== '' && !options.some(([v]) => v === val)) {
    const o = el('option', null, val + '（原值）');
    o.value = val;
    s.appendChild(o);
  }
  s.value = val;
  s.addEventListener('change', () => { dirty = true; s.classList.add('changed'); });
  return s;
}

function renderModes() {
  const box = $('modes');
  box.textContent = '';
  selectedMode = detectMode();
  MODES.forEach((m) => {
    const lab = el('label', 'mode' + (m.id === selectedMode ? ' on' : ''));
    const rb = el('input');
    rb.type = 'radio';
    rb.name = '__mode';
    rb.value = m.id;
    rb.checked = m.id === selectedMode;
    rb.addEventListener('change', () => {
      selectedMode = m.id;
      modeDirty = true;
      dirty = true;
      box.querySelectorAll('.mode').forEach((x) => x.classList.remove('on'));
      lab.classList.add('on');
    });
    const t = el('span', 'mode-t', m.name);
    if (m.tag) t.appendChild(el('i', null, m.tag));
    lab.appendChild(rb);
    lab.appendChild(t);
    lab.appendChild(el('span', 'mode-d', m.desc));
    box.appendChild(lab);
  });
  $('modeNote').textContent = selectedMode ? '' : '当前配置不属于任何预设模式（自定义），选择上面任一模式会覆盖相关设置。';
}

function renderCommon() {
  const box = $('common');
  box.textContent = '';

  // 连续对话
  box.appendChild(fieldRow('连续对话', selInput('continuous',
    [['1', '开（说完自动等你下一句）'], ['0', '关（说完回到待唤醒）']],
    confVal('continuous') || '1')));

  // 唤醒提示音：只给"选择"，不给手填路径
  const cur = confVal('wake_prompt_wav');
  const curName = cur ? cur.split('/').pop() : '';
  let kind = 'default';
  if (cur === 'none') kind = 'none';
  else if (curName && wavFiles.includes(curName)) kind = 'wav';
  else if (cur) kind = 'other';   // 配置里是个不存在的文件名，保留可选

  const wakeOpts = [
    ['default', '默认音效（wakeup_response_5.wav）'],
    ['none', '内置合成音（设备自带的“叮”）'],
  ];
  wavFiles.forEach((n) => wakeOpts.push(['wav:' + n, n]));
  if (kind === 'other') wakeOpts.push(['wav:' + curName, curName + '（当前，文件不在目录里）']);

  const wakeSel = selInput('__wake_kind', wakeOpts,
    kind === 'wav' ? ('wav:' + curName) : kind);

  const wakePath = el('input');
  wakePath.type = 'hidden';
  wakePath.name = 'wake_prompt_wav';
  const applyKind = (k) => {
    if (k === 'default') wakePath.value = '';
    else if (k === 'none') wakePath.value = 'none';
    else if (k.startsWith('wav:')) wakePath.value = wavDir + '/' + k.slice(4);
    else wakePath.value = '';
  };
  applyKind(wakeSel.value);
  wakeSel.addEventListener('change', () => {
    applyKind(wakeSel.value);
    dirty = true;
    wakeSel.classList.add('changed');
  });

  box.appendChild(fieldRow('唤醒提示音', wakeSel));
  box.appendChild(wakePath);   // 隐藏字段：真正提交的值

  // ESPHome/HA独立唤醒提示音：默认内置短“叮”，可与小智默认人声“在呢”不同。
  // 只列设备提示音目录实际存在的WAV，不允许手填路径；空值=内置合成音。
  const espCur = confVal('esphome_wake_prompt_wav');
  const espCurName = (espCur && espCur !== 'same' && !['none', 'default'].includes(espCur))
    ? espCur.split('/').pop() : '';
  let espKind = 'chime';
  if (espCur === 'same') espKind = 'same';
  else if (espCur === 'none') espKind = 'chime';
  else if (espCur === 'default' || espCur === 'wakeup_response_5.wav') espKind = 'default';
  else if (espCur && wavFiles.includes(espCurName)) espKind = 'wav';
  else if (espCur) espKind = 'other';
  const espOpts = [
    ['chime', '内置合成音“叮”（默认，与小智不同）'],
    ['same', '跟随小智当前唤醒音'],
    ['default', '人声默认（wakeup_response_5.wav）'],
  ];
  wavFiles.forEach((n) => espOpts.push(['wav:' + n, n]));
  if (espKind === 'other') espOpts.push(['wav:' + espCurName, espCurName + '（当前，文件不在目录里）']);
  const espSel = selInput('__esp_wake_kind', espOpts,
    espKind === 'wav' ? ('wav:' + espCurName) : espKind);
  const espPath = el('input');
  espPath.type = 'hidden';
  espPath.name = 'esphome_wake_prompt_wav';
  const applyEspKind = (k) => {
    if (k === 'chime' || k === 'none') espPath.value = '';
    else if (k === 'same') espPath.value = 'same';
    else if (k === 'default') espPath.value = wavDir + '/wakeup_response_5.wav';
    else if (k.startsWith('wav:')) espPath.value = wavDir + '/' + k.slice(4);
    else espPath.value = '';
  };
  applyEspKind(espSel.value);
  espSel.addEventListener('change', () => {
    applyEspKind(espSel.value);
    dirty = true;
    espSel.classList.add('changed');
  });
  box.appendChild(fieldRow('ESPHome/HA唤醒提示音', espSel));
  box.appendChild(espPath);

  // 打断灵敏度（三档，不允许自由输入；原值不在三档内时保留"原值"选项）
  const sens = confVal('interrupt_frames');
  box.appendChild(fieldRow('打断灵敏度', selInput('interrupt_frames', [
    ['4', '灵敏（240ms 就打断，可能误触发）'],
    ['6', '标准（360ms，推荐）'],
    ['8', '保守（480ms，短句可能打不断）'],
  ], sens || '6')));

  // 退出词：整块布局（标签在上，内置词条在下，追加框在最下）
  const ex = confVal('exit_words_extra');
  const blk = el('div', 'field-block');
  blk.appendChild(el('label', null, '退出词'));
  const chips = el('div', 'chips');
  BUILTIN_EXIT.forEach((w) => chips.appendChild(el('span', 'chip', w)));
  blk.appendChild(chips);
  const exIn = el('input');
  exIn.type = 'text';
  exIn.name = 'exit_words_extra';
  exIn.spellcheck = false;
  exIn.placeholder = '追加退出词，多个用 | 分隔，例如：先这样|不聊了';
  exIn.value = ex;
  exIn.addEventListener('input', () => { dirty = true; exIn.classList.add('changed'); });
  blk.appendChild(exIn);
  blk.appendChild(el('p', 'note', '上面是内置的 6 个，不可删除；这里只能追加。'));
  box.appendChild(blk);
}

// 对话时音乐压到的比例。用固定档位而不是数字框：0~1 的浮点框很容易输成 0.02，
// 校验不会拦（合法值），结果静默变成"音乐几乎没了"，很难查。
const DUCK_STEPS = [
  ['0', '静音（进度继续）'],
  ['0.1', '10%'],
  ['0.2', '20%（默认）'],
  ['0.3', '30%'],
  ['0.5', '50%'],
];

function renderDlna() {
  const box = $('dlna');
  if (!box) return;
  box.textContent = '';

  // 开关：缺省按开（程序默认值就是 1）
  const on = confVal('dlna');
  box.appendChild(fieldRow('媒体投放（DLNA）',
    selInput('dlna', [['1', '开'], ['0', '关']], on === '' ? '1' : on)));

  // 名字：留空 = 自动（小智音箱-MAC 后六位）
  const name = el('input');
  name.type = 'text';
  name.name = 'dlna_name';
  name.spellcheck = false;
  name.value = confVal('dlna_name');
  name.placeholder = '留空 = 小智音箱-<MAC 后六位>';
  name.addEventListener('input', () => { dirty = true; name.classList.add('changed'); });
  box.appendChild(fieldRow('手机里显示的名称', name));

  const duck = confVal('dlna_duck');
  box.appendChild(fieldRow('对话时音乐音量比例',
    selInput('dlna_duck', DUCK_STEPS, duck === '' ? '0.2' : duck)));

  const lg = confVal('dlna_log');
  box.appendChild(fieldRow('投放报文日志',
    selInput('dlna_log', [['1', '开'], ['0', '关']], lg === '' ? '0' : lg)));

  // ---- Sendspin（Music Assistant 推流播放端，独立于 DLNA）----
      // 与 DLNA 不互斥：两路同时放会叠加出声（沿用 X1 小智 0.2.3 逻辑）。
  box.appendChild(el('div', 'block-h', 'Sendspin（Music Assistant）'));
  const ssOn = confVal('sendspin');
  box.appendChild(fieldRow('Sendspin 推流',
    // 缺失键时核心默认开启（xz_config.h sendspin=1）；旧页面默认选关，保存无关配置会误关推流。
    selInput('sendspin', [['1', '开（默认）'], ['0', '关']], ssOn === '' ? '1' : ssOn)));

  const ssName = el('input');
  ssName.type = 'text';
  ssName.name = 'sendspin_name';
  ssName.spellcheck = false;
  ssName.value = confVal('sendspin_name');
  ssName.placeholder = '留空 = 与 DLNA 同名（小智音箱-<MAC 后六位>）';
  ssName.addEventListener('input', () => { dirty = true; ssName.classList.add('changed'); });
  box.appendChild(fieldRow('MA 里显示的名称', ssName));

  const ssGain = el('input');
  ssGain.type = 'number';
  ssGain.step = '1';
  ssGain.min = '-30';
  ssGain.max = '12';
  ssGain.name = 'sendspin_gain_db';
  ssGain.value = confVal('sendspin_gain_db') === '' ? '-6' : confVal('sendspin_gain_db');
  ssGain.addEventListener('input', () => { dirty = true; ssGain.classList.add('changed'); });
  box.appendChild(fieldRow('数字增益 (dB，默认 -6)', ssGain));

  const ssSync = confVal('sendspin_sync');
  box.appendChild(fieldRow('多房间同步',
    selInput('sendspin_sync', [['1', '开（按时间戳对齐，推荐）'], ['0', '关（收到就播）']],
      ssSync === '' ? '1' : ssSync)));

  box.appendChild(el('p', 'note',
    '改完需重启 xiaozhi 才生效。DLNA 端口固定 8090、Sendspin 固定 8928（不开放修改）。' +
    'Sendspin 的配对码在本区下方“配对信息”显示：在 Music Assistant 播放器设置里粘贴即可。'));
}

/* ---------------- 总体功能 / 运行状态 / 保存提示 ---------------- */

function cfgControl(key) {
  const all = document.querySelectorAll('input[name],select[name]');
  for (const c of all) if (c.name === key) return c;
  return null;
}

function draftBool(key) {
  const c = cfgControl(key);
  // 总体区的隐藏表单值是提交载体；未改动前必须以设备已保存配置为准，
  // 否则页面初值会错误地显示HTML默认值（例如声学校准实际为1却显示关）。
  const raw = (c && c.type === 'hidden' && !changedCfgKeys.has(key))
    ? confVal(key)
    : (c ? String(c.value) : confVal(key));
  return raw === '' ? DEFAULT_ON.has(key) : raw === '1';
}

function setPill(id, text, cls) {
  const p = $(id);
  if (!p) return;
  p.textContent = text;
  p.className = 'state-pill' + (cls ? ' ' + cls : '');
}

function updateDirtyUI() {
  const dock = $('saveDock');
  if (dock) dock.classList.toggle('show', !!dirty);
  const hint = $('ovHint');
  if (hint) {
    if (!cfgData) hint.textContent = '读取配置中…';
    else if (!dirty) hint.textContent = '已保存配置';
    else if (changedCfgKeys.size) hint.textContent = '有 ' + changedCfgKeys.size + ' 项总体开关待应用';
    else hint.textContent = '有未保存更改';
  }
}

function setDraftConfig(key, on) {
  const c = cfgControl(key);
  if (!c) return;
  c.value = on ? '1' : '0';
  c.classList.add('changed');
  changedCfgKeys.add(key);
  dirty = true;
  updateDirtyUI();
  renderOverall(lastDevice);
}

function renderOverall(d) {
  if (cfgData) {
    const keys = ['xiaozhi', 'esphome', 'dlna', 'sendspin', 'bt_speaker', 'bt_proxy'];
    keys.forEach((key) => {
      const cb = document.querySelector('#overall input[data-cfg="' + key + '"]');
      const c = cfgControl(key);
      const on = draftBool(key);
      if (cb) cb.checked = on;
      if (c && c.type === 'hidden') c.value = on ? '1' : '0';
      const pending = changedCfgKeys.has(key);
      let text = on ? '已开启' : '已关闭';
      let cls = on ? 'on' : 'off';
      if (pending) { text = on ? '已开启 · 待应用' : '已关闭 · 待应用'; cls = 'pending'; }
      else if (on && d) {
        if (key === 'xiaozhi') {
          if (d.net) text = '在线';
        } else if (key === 'esphome') {
          const e = d.esphome || {};
          if (e.connected) text = '已连接 HA';
          else if (e.configured) text = '等待 HA';
        } else if (key === 'dlna') {
          const v = d.dlna || {};
          if (v.playing) text = '播放中';
          else if (v.enabled) text = '运行中';
        } else if (key === 'sendspin') {
          const v = d.sendspin || {};
          if (v.connected) text = v.playing ? '播放中' : '已连接';
          else if (v.enabled) text = '等待 MA';
        } else if (key === 'bt_speaker') {
          const v = d.bt_audio || {};
          if (v.playing) text = v.ducking ? '播放中 · 压音' : '播放中';
          else if (v.running) text = '等待手机';
          else if (v.enabled) text = '启动中/异常';
        }
      }
      const ids = { xiaozhi: 'ovXiaozhi', esphome: 'ovEsphome', dlna: 'ovDlna', sendspin: 'ovSendspin', bt_speaker: 'ovBtSpeaker', bt_proxy: 'ovBt' };
      setPill(ids[key], text, cls);
    });
  }
  const ab = $('ovAirplay');
  if (ab) {
    ab.classList.toggle('on', airplayActive);
    ab.setAttribute('aria-checked', airplayActive ? 'true' : 'false');
    ab.disabled = airplayBusy;
  }
  const ap = d && d.airplay ? d.airplay : {};
  setPill('ovAirplayState', airplayBusy ? '切换中…' : (airplayActive ? (ap.playing ? '播放中' : '已开启') : '已关闭'),
    airplayBusy ? 'pending' : (airplayActive ? 'on' : 'off'));
  const led = d && d.led ? d.led : null;
  const ledShort = { auto: '跟随语音', solid: '常亮', breathe: '呼吸', spin: '旋转流光', rainbow: '环形彩虹' };
  setPill('ovLed', led ? (ledShort[led.effect] || led.effect) : '—', led && led.effect !== 'auto' ? 'on' : 'neutral');
  if (d) {
    const vp = d.voiceprint || {};
    const members = Array.isArray(vp.speakers) ? vp.speakers.length : 0;
    $('ovVp').textContent = vp.enabled ? (members + ' 位成员') : '未启用';
    $('ovVp').className = 'state-pill ' + (vp.enabled ? 'on' : 'neutral');
    const alarms = Array.isArray(d.alarms) ? d.alarms : [];
    $('ovAlarm').textContent = alarms.length ? (alarms.length + ' 个计划') : '暂无计划';
    $('ovAlarm').className = 'state-pill ' + (alarms.length ? 'on' : 'neutral');
    const ca = d.calib || {};
    setPill('ovCalibLive', ca.enabled ? (ca.busy ? '测量中…' : (ca.has_result ? '已有结果' : '可开始')) : '不可用',
      ca.enabled ? (ca.busy ? 'pending' : (ca.has_result ? 'on' : 'neutral')) : 'off');
  } else {
    ['ovVp', 'ovAlarm', 'ovCalibLive'].forEach((id) => { if ($(id)) $(id).textContent = '—'; });
  }
}

function renderServiceStatus(d) {
  const dl = $('stDlna');
  if (!dl) return;
  if (!d) {
    dl.textContent = '—';
    $('stLed').textContent = '—';
    return;
  }
  const v = d.dlna || {};
  if (!v.enabled) dl.textContent = '未运行（配置 dlna=0）';
  else {
    let s = v.playing ? '正在播放' : '就绪';
    if (v.state) s += ' · ' + v.state;
    if (v.title) s += ' · ' + v.title;
    if (v.ducking) s += ' · 对话压音中';
    if (v.last_error) s += ' · 错误: ' + v.last_error;
    dl.textContent = s;
  }
  const led = d.led || {};
  $('stLed').textContent = (LED_EFFECT_TEXT[led.effect] || led.effect || '未知') +
    (led.effect !== 'auto' ? (' · 亮度 ' + led.brightness + '% · ' + (led.visible ? '正在显示' : '当前被语音状态覆盖')) : ' · 待机熄灭');
}

function renderAdvanced() {
  const box = $('advanced');
  box.textContent = '';
  const groups = new Map();
  (cfgData.fields || []).forEach((f) => {
    if (MODE_KEYS.has(f.key) || COMMON_KEYS.has(f.key) || DLNA_KEYS.has(f.key) ||
        OVERALL_KEYS.has(f.key) || ASSISTANT_KEY_SET.has(f.key) ||
        HIDDEN.has(f.key)) return;
    if (!groups.has(f.group)) groups.set(f.group, []);
    groups.get(f.group).push(f);
  });
  groups.forEach((fields, name) => {
    const fs = el('fieldset');
    fs.appendChild(el('legend', null, name));
    fields.forEach((f) => {
      const row = el('div', 'field');
      const lb = el('label', null, LABELS[f.key] || f.key);
      if (!f.present) lb.classList.add('absent');
      row.appendChild(lb);
      row.appendChild(makeInput(f));
      fs.appendChild(row);
    });
    box.appendChild(fs);
  });
  if (!box.children.length) box.appendChild(el('p', 'note', '没有可显示的高级项。'));
}

function renderAssistantFields() {
  const box = $('assistantFields');
  if (!box) return;
  box.textContent = '';
  const byKey = new Map((cfgData.fields || []).map((f) => [f.key, f]));
  ASSISTANT_KEYS.forEach((key) => {
    const f = byKey.get(key);
    if (!f) return;
    const row = el('div', 'field');
    const lb = el('label', null, LABELS[f.key] || f.key);
    if (!f.present) lb.classList.add('absent');
    row.appendChild(lb);
    if (key === 'xiaozhi_wake_word' || key === 'esphome_wake_word') {
      // 自定义路由：从厂商离线引擎真正支持的六个词里选择，而不是任意文本导致永不命中。
      const sel = el('select');
      sel.name = key;
      const fallback = key === 'xiaozhi_wake_word' ? '小智小智' : '天猫精灵';
      const cur = f.present && f.value ? String(f.value) : fallback;
      BUILTIN_WAKE_WORDS.forEach((w) => {
        const o = el('option', null, w);
        o.value = w;
        sel.appendChild(o);
      });
      if (!BUILTIN_WAKE_WORDS.includes(cur)) {
        const o = el('option', null, cur + '（当前词表自定义项）');
        o.value = cur;
        sel.appendChild(o);
      }
      sel.value = cur;
      sel.addEventListener('change', () => {
        const otherName = key === 'xiaozhi_wake_word' ? 'esphome_wake_word' : 'xiaozhi_wake_word';
        const other = box.querySelector(`select[name="${otherName}"]`);
        if (other && other.value === sel.value) {
          // 两个助手必须用不同词；冲突时自动给另一方换一个可用内置词，后端还会再次拒绝相同值。
          const alt = BUILTIN_WAKE_WORDS.find((w) => w !== sel.value);
          if (alt) {
            if (key === 'xiaozhi_wake_word') {
              other.value = alt;
              other.classList.add('changed');
            } else {
              sel.value = alt;
            }
          }
        }
        dirty = true;
        sel.classList.add('changed');
      });
      row.appendChild(sel);
    } else {
      row.appendChild(makeInput(f));
    }
    box.appendChild(row);
  });
  if (box.children.length) {
    box.appendChild(el('p', 'note',
      '两个助手分别定义唤醒词，可选：小智小智、天猫精灵、小美小美、小秘书、小管家、你好天猫（厂商离线模型内置词，非任意文本）。两词必须不同，冲突时页面自动调整另一方、后端也会拒绝；保存并重启生效。'));
  }
}

function makeInput(f) {
  let elx;
  if (f.type === 'bool') {
    elx = el('select');
    [['1', '开'], ['0', '关']].forEach(([v, t]) => {
      const o = el('option', null, t);
      o.value = v;
      elx.appendChild(o);
    });
  } else if (f.type === 'enum') {
    elx = el('select');
    (f.enums || '').split(',').forEach((v) => {
      if (!v) return;
      const o = el('option', null, v);
      o.value = v;
      elx.appendChild(o);
    });
  } else if (f.type === 'int' || f.type === 'float') {
    elx = el('input');
    elx.type = 'number';
    elx.step = (f.type === 'int') ? '1' : '0.01';
    if (typeof f.min === 'number') elx.min = String(f.min);
    if (typeof f.max === 'number') elx.max = String(f.max);
  } else {
    elx = el('input');
    elx.type = 'text';
    elx.spellcheck = false;
  }
  elx.name = f.key;
  elx.value = f.present ? f.value : '';
  if (elx.tagName === 'SELECT' && f.present && elx.value !== f.value) {
    const o = el('option', null, f.value + '（原值）');
    o.value = f.value;
    elx.appendChild(o);
    elx.value = f.value;
  }
  if (!f.present) elx.placeholder = '未设置（用默认值）';
  if (f.secret) elx.placeholder = '已打码，不改请留空';
  elx.addEventListener('input', () => { dirty = true; elx.classList.add('changed'); });
  elx.addEventListener('change', () => { dirty = true; elx.classList.add('changed'); });
  return elx;
}

function renderConfig(data) {
  cfgData = data;
  changedCfgKeys = new Set();
  modeDirty = false;
  $('cfgPath').textContent = data.path || '';
  renderModes();
  renderCommon();
  renderDlna();
  renderAssistantFields();
  renderAdvanced();
  // 配置里的音量是"持久值"，页面初次加载或保存后用它校准
  if (!volDragging) setVolUI(confVal('volume') || '50');
  renderOverall(lastDevice);
  updateDirtyUI();
}

async function loadConfig() {
  try {
    renderConfig(await jget('/api/config'));
  } catch (e) {
    $('saveMsg').textContent = '读取配置失败：' + e.message;
    $('saveMsg').className = 'msg err';
  }
}

async function saveConfig(andRestart) {
  const btn = andRestart ? $('saveRestart') : $('save');
  const ovBtn = $('ovSave');
  const msg = $('saveMsg');
  btn.disabled = true;
  if (ovBtn) ovBtn.disabled = true;
  msg.textContent = '保存中…';
  msg.className = 'msg';

  const body = new URLSearchParams();

  // 模式：只有用户主动切换过才写，避免覆盖手工调整
  if (modeDirty && selectedMode) {
    const m = MODES.find((x) => x.id === selectedMode);
    if (m) Object.entries(m.conf).forEach(([k, v]) => body.append(k, v));
  }

  // 常用 + 媒体投放 + 高级：只提交有 name 的控件
  [$('overall'), $('common'), $('dlna'), $('assistantFields'), $('advanced')].forEach((box) => {
    if (!box) return;
    box.querySelectorAll('input[name],select[name]').forEach((e) => {
      if (!e.name || e.name.startsWith('__')) return;
      // 有name的隐藏配置字段（提示音路径）即使为空也必须提交：空=恢复默认/内置音。
      // 旧逻辑跳过会让用户永远无法从自定义WAV切回默认；未改字段后端会按值相等跳过。
      body.append(e.name, e.value);
    });
  });

  // 音量条不在表单里，单独提交（持久化到 conf）
  const vr = $('volRange');
  if (vr) body.append('volume', vr.value);

  try {
    const r = await jpost('/api/config', body);
    if (r.ok) {
      if (!r.changed || !r.changed.length) {
        msg.textContent = '没有变化';
        msg.className = 'msg';
        if (andRestart) {
          msg.textContent = '没有变化，仍按你的要求重启…';
          await doRestart(null, "已保存并重启");
          return;
        }
      } else {
        msg.textContent = '已保存：' + r.changed.join(', ') + (r.need_restart ? '（需重启 xiaozhi 生效）' : '');
        msg.className = 'msg ok';
      }
      dirty = false;
      changedCfgKeys.clear();
      await loadConfig();
      if (andRestart) {
        msg.textContent = '已保存，正在重启…';
        await doRestart(null, "已保存并重启");
      }
    } else {
      msg.textContent = r.error || '保存失败';
      msg.className = 'msg err';
    }
  } catch (e) {
    msg.textContent = '保存失败：' + e.message;
    msg.className = 'msg err';
  } finally {
    btn.disabled = false;
    if (ovBtn) ovBtn.disabled = false;
    updateDirtyUI();
  }
}

/* ---------------- 重启 ---------------- */

// 真正执行重启（不弹确认）。msgEl 指定把结果写进哪个提示位：
// "保存并重启"写 saveMsg，独立的"重启"按钮写 restartMsg。
async function doRestart(msgEl, okText) {
  const msg = msgEl || $('saveMsg');
  try {
    const r = await jpost('/api/restart', new URLSearchParams());
    if (msg) {
      msg.textContent = r.ok ? (okText || '已重启') : ('重启脚本返回 ' + r.rc);
      msg.className = 'msg ' + (r.ok ? 'ok' : 'err');
    }
    const parts = [];
    if (r.out) parts.push(r.out.trim());
    if (r.tail) parts.push('--- stdout.log ---\n' + r.tail.trim());
    if (parts.length) {
      const out = $('restartOut');
      if (out) {
        out.hidden = false;
        out.textContent = parts.join('\n\n');
      }
    }
    return r;
  } catch (e) {
    if (msg) {
      msg.textContent = '重启失败：' + e.message;
      msg.className = 'msg err';
    }
    return null;
  }
}

async function restartXiaozhi() {
  if (!confirm('重启 xiaozhi？语音助手会中断约 5~10 秒。')) return;
  const btn = $('restart');
  const msg = $('restartMsg');
  btn.disabled = true;
  msg.textContent = '重启中…';
  msg.className = 'msg';
  try {
    await doRestart(msg, '已重启');
  } finally {
    btn.disabled = false;
  }
}

/* ---------------- 启动 ---------------- */

async function loadVersion() {
  try {
    const h = await jget('/api/health');
    $('ver').textContent = 'webui ' + h.version + ' · pid ' + h.pid;
  } catch (e) {
    /* 忽略 */
  }
}

function startPolling() {
  if (pollTimer) return;
  poll();
  pollTimer = setInterval(poll, 1000);
}

function stopPolling() {
  if (!pollTimer) return;
  clearInterval(pollTimer);
  pollTimer = null;
}

$('save').addEventListener('click', () => saveConfig(false));
$('saveRestart').addEventListener('click', () => saveConfig(true));
$('restart').addEventListener('click', restartXiaozhi);
$('askXiaozhi').addEventListener('click', () => askAssistant('xiaozhi'));
$('askEsphome').addEventListener('click', () => askAssistant('esphome'));
$('airplayToggle').addEventListener('click', toggleAirplayMode);
$('airplayAuto').addEventListener('click', toggleAirplayAutostart);
$('vpEnroll').addEventListener('click', vpEnrollFromUi);
$('vpTest').addEventListener('click', () => vpPost({ action: 'test' }));
$('calibStart').addEventListener('click', startCalibration);
$('vpClear').addEventListener('click', async () => {
  if (confirm('清空全部声纹成员？此操作不可撤销。')) await vpPost({ action: 'clear' });
});
try {
  const savedHaUrl = sessionStorage.getItem('xz_ha_url');
  const savedHaToken = sessionStorage.getItem('xz_ha_token');
  if (savedHaUrl) $('haUrl').value = savedHaUrl;
  if (savedHaToken) $('haToken').value = savedHaToken;
  const savedRadioUrl = sessionStorage.getItem('xz_radio_url');
  $('radioUrl').value = savedRadioUrl || CNR_CNR1_URL;
} catch (e) { /* 无 storage 时忽略 */ }
if (!$('radioUrl').value) $('radioUrl').value = CNR_CNR1_URL;
$('radioCnrPlay').addEventListener('click', () => { $('radioUrl').value = CNR_CNR1_URL; radioPost('play'); });
$('radioPlayCustom').addEventListener('click', () => radioPost('play'));
$('radioHaStop').addEventListener('click', () => radioPost('stop'));
$('haUrl').addEventListener('change', radioFieldsToSession);
$('haToken').addEventListener('change', radioFieldsToSession);
$('radioUrl').addEventListener('change', radioFieldsToSession);
$('alarmAdd').addEventListener('click', addAlarmFromUi);
$('ledEffect').addEventListener('change', ledSyncControls);
$('ledBrightness').addEventListener('input', ledSyncControls);
$('ledApply').addEventListener('click', () => ledApply($('ledEffect').value));
$('ledAuto').addEventListener('click', () => ledApply('auto'));
$('quickMute').addEventListener('click', toggleMuteQuick);
document.querySelectorAll('#overall input[data-cfg]').forEach((cb) => {
  cb.addEventListener('change', () => setDraftConfig(cb.dataset.cfg, cb.checked));
});
$('ovAirplay').addEventListener('click', toggleAirplayMode);
$('ovCalibRun').addEventListener('click', startCalibration);
function jumpToDetail(groupId, targetId) {
  const target = $(targetId);
  const group = $(groupId);
  if (group) {
    group.open = true;
    const chev = group.querySelector('.chev');
    if (chev) chev.textContent = '收起';
  }
  if (target) target.scrollIntoView({ behavior: 'smooth', block: 'start' });
}
$('ovVpJump').addEventListener('click', () => jumpToDetail('enhanceGroup', 'voiceprintCard'));
$('ovAlarmJump').addEventListener('click', () => jumpToDetail('lifeGroup', 'alarmList'));
$('ovLedJump').addEventListener('click', () => {
  jumpToDetail('enhanceGroup', 'ledCard');
});
$('ovSave').addEventListener('click', () => {
  if (!dirty) {
    $('ovHint').textContent = '没有未保存的更改';
    return;
  }
  saveConfig(true);
});
document.querySelectorAll('details.group').forEach((g) => {
  g.addEventListener('toggle', () => {
    const chev = g.querySelector('.chev');
    if (chev) chev.textContent = g.open ? '收起' : '展开';
  });
});

document.addEventListener('visibilitychange', () => {
  if (document.hidden) stopPolling();
  else startPolling();
});

window.addEventListener('beforeunload', (e) => {
  if (!dirty) return;
  e.preventDefault();
  e.returnValue = '';
});

loadVersion();
loadLed();
initVolume();
loadWavs().then(loadConfig);
startPolling();
