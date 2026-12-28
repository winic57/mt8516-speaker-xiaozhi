<#
deploy.ps1 — 将叮咚 mini2 小智移植版部署到当前 ADB 设备（只写 /data 与 /tmp）

用法（在 Windows PowerShell 中）：
  powershell -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode runtime
  powershell -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode assets
  powershell -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode boot
  powershell -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode webui
  powershell -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode all

说明：
  - runtime：热更新 strip 后的二进制（.new → mv 原子替换），不重启。
  - assets ：上传提示音、唤醒库/模型、AEC 模型、唤醒词表；配置仅在设备不存在时上传。
              -ForceConfig 会先备份再覆盖（一般不要用，设备身份/后端配置是设备专属）。
  - webui  ：部署配套小智控制台 0.2.3-dingdong.1（/data/xiaozhi/webui，8080/tcp）。
  - boot   ：上传启停脚本并替换 /data/dingdong/factory/uart（旧文件先备份为 .before-xiaozhi）。
             不自动重启；重启由人确认后另行执行。
  - 不删除任何原厂音频或其他文件；清理旧资产见 docs/DEPLOY.md。
#>
param(
  [ValidateSet('runtime', 'assets', 'webui', 'boot', 'all')]
  [string]$Mode = 'runtime',
  [string]$Adb = 'D:\adb\adb.exe',
  [string]$Serial = '',
  [switch]$ForceConfig,
  [switch]$Reboot
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $Root
$Bin = Join-Path $Root 'build\xiaozhi_aarch64.stripped'
if (-not (Test-Path -LiteralPath $Adb)) { throw "adb not found: $Adb" }
if (-not (Test-Path -LiteralPath $Bin)) { throw "stripped binary not found: $Bin (run scripts\strip.sh first)" }

function Adb-Call {
  param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest)
  $prefix = @()
  if ($Serial) { $prefix = @('-s', $Serial) }
  # Windows PowerShell 5 会把原生命令写到 stderr 的进度行（adb push 正常也会写）
  # 当成终止错误；这里临时改为 Continue，只以退出码判定失败。
  $oldEap = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    $out = & $Adb @prefix @Rest 2>&1
    $code = $LASTEXITCODE
  } finally {
    $ErrorActionPreference = $oldEap
  }
  if ($code -ne 0) {
    $text = ($out | Out-String).Trim()
    throw "adb failed ($code): $($Rest -join ' ')`n$text"
  }
  return $out
}

function Remote-Size {
  param([string]$Path)
  $s = (Adb-Call shell "wc -c < $Path") | Select-Object -First 1
  return [int64]("$s".Trim())
}

# 设备没有sha256sum；少量文件拉回主机做内容校验，不依赖大小或修改时间。
function Get-RemoteSha256 {
  param([string]$Path)
  $tmp = Join-Path ([System.IO.Path]::GetTempPath()) ("xinference-deploy-" + [guid]::NewGuid().ToString('N') + '.bin')
  Adb-Call pull $Path $tmp | Out-Null
  $digest = Get-FileHash -LiteralPath $tmp -Algorithm SHA256
  $hash = $digest.Hash
  Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
  return $hash
}

function Get-WebUiToken {
  param([string]$ConfigPath)
  if (-not (Test-Path -LiteralPath $ConfigPath)) { throw "webui config not found: $ConfigPath" }
  $line = Get-Content -LiteralPath $ConfigPath | Where-Object { $_ -match '^\s*web_token\s*=' } | Select-Object -First 1
  if (-not $line) { throw "webui config must define a non-empty web_token; refusing insecure deployment" }
  $token = ($line -replace '^\s*web_token\s*=\s*', '').Trim()
  if ([string]::IsNullOrWhiteSpace($token)) { throw "webui web_token is empty; set a high-entropy token before deployment" }
  return $token
}

function Push-Verified {
  param([string]$Local, [string]$Remote)
  $want = (Get-Item -LiteralPath $Local).Length
  Adb-Call push $Local $Remote | Out-Null
  $got = Remote-Size $Remote
  if ($got -ne $want) { throw "size mismatch ${Remote}: local=$want remote=$got" }
  Write-Host ("  ok {0} ({1} bytes)" -f $Remote, $got)
}

Write-Host "device:"
$devicePrefix = @()
if ($Serial) { $devicePrefix = @('-s', $Serial) }
& $Adb @devicePrefix devices -l

# ---------- runtime ----------
if ($Mode -in @('runtime', 'all')) {
  Write-Host "[runtime] upload stripped binary"
  Adb-Call shell 'mkdir -p /data/xiaozhi' | Out-Null
  Push-Verified $Bin '/data/xiaozhi/xiaozhi_aarch64.new'
  Adb-Call shell 'chmod 755 /data/xiaozhi/xiaozhi_aarch64.new; mv -f /data/xiaozhi/xiaozhi_aarch64.new /data/xiaozhi/xiaozhi_aarch64; sync' | Out-Null
  $got = Remote-Size '/data/xiaozhi/xiaozhi_aarch64'
  $want = (Get-Item -LiteralPath $Bin).Length
  if ($got -ne $want) { throw "installed binary size mismatch: $got != $want" }
  Write-Host ("  installed /data/xiaozhi/xiaozhi_aarch64 ({0} bytes)" -f $got)
}

# ---------- assets ----------
if ($Mode -in @('assets', 'all')) {
  Write-Host "[assets] prompts / wake / aec / config"
  Adb-Call shell 'mkdir -p /data/xiaozhi/prompts/activation /data/xiaozhi/vendor /data/xiaozhi/aec' | Out-Null
  $files = @(
    @('deploy\wake_words.conf', '/data/xiaozhi/wake_words.conf'),
    @('deploy\vendor\libwakeup_sync_api.so', '/data/xiaozhi/vendor/libwakeup_sync_api.so'),
    @('deploy\vendor\wakeup.v5.0.5.0715.bin.x1', '/data/xiaozhi/vendor/wakeup.v5.0.5.0715.bin.x1'),
    @('deploy\aec\dtln_aec_128_1.tflite', '/data/xiaozhi/aec/dtln_aec_128_1.tflite'),
    @('deploy\prompts\volume.wav', '/data/xiaozhi/prompts/volume.wav'),
    @('deploy\prompts\offline.wav', '/data/xiaozhi/prompts/offline.wav'),
    @('deploy\prompts\wakeup_response_5.wav', '/data/xiaozhi/prompts/wakeup_response_5.wav'),
    @('deploy\prompts\wakeup_xionger.wav', '/data/xiaozhi/prompts/wakeup_xionger.wav')
  )
  Get-ChildItem -LiteralPath (Join-Path $Root 'deploy\prompts\activation') -File -Filter '*.wav' | ForEach-Object {
    $files += ,@(('deploy\prompts\activation\' + $_.Name), ('/data/xiaozhi/prompts/activation/' + $_.Name))
  }
  foreach ($pair in $files) {
    Push-Verified (Join-Path $Root $pair[0]) $pair[1]
  }
  # 程序资源只读即可；库保持普通文件权限供 dlopen。
  Adb-Call shell 'chmod 644 /data/xiaozhi/wake_words.conf /data/xiaozhi/vendor/* /data/xiaozhi/aec/* /data/xiaozhi/prompts/*.wav /data/xiaozhi/prompts/activation/*.wav; sync' | Out-Null

  # 蓝牙音箱桥接：glibc助手由核心按需fork/exec；ALSA配置只作用于该子进程。
  Write-Host '[assets] bluetooth A2DP sink bridge helper'
  $btHelper = Join-Path $Root 'bt\bt_audio_helper'
  if (-not (Test-Path -LiteralPath $btHelper)) { throw "missing $btHelper (run bt/build_helper.sh in WSL)" }
  Adb-Call shell 'mkdir -p /data/xiaozhi/bt' | Out-Null
  Push-Verified $btHelper '/data/xiaozhi/bt/bt_audio_helper.new'
  Push-Verified (Join-Path $Root 'bt\asound.conf') '/data/xiaozhi/bt/asound.conf.new'
  Adb-Call shell 'chmod 755 /data/xiaozhi/bt/bt_audio_helper.new; chmod 644 /data/xiaozhi/bt/asound.conf.new; mv -f /data/xiaozhi/bt/bt_audio_helper.new /data/xiaozhi/bt/bt_audio_helper; mv -f /data/xiaozhi/bt/asound.conf.new /data/xiaozhi/bt/asound.conf; sync' | Out-Null

  $exists = ((Adb-Call shell 'if [ -f /data/xiaozhi/xiaozhi.conf ]; then echo yes; else echo no; fi') | Select-Object -First 1).Trim()
  if ($exists -eq 'no') {
    Push-Verified (Join-Path $Root 'deploy\xiaozhi.conf') '/data/xiaozhi/xiaozhi.conf.new'
    Adb-Call shell 'mv /data/xiaozhi/xiaozhi.conf.new /data/xiaozhi/xiaozhi.conf; chmod 644 /data/xiaozhi/xiaozhi.conf; sync' | Out-Null
    Write-Host '  installed initial /data/xiaozhi/xiaozhi.conf'
  } elseif ($ForceConfig) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    Adb-Call shell "cp -a /data/xiaozhi/xiaozhi.conf /data/xiaozhi/xiaozhi.conf.bak-$stamp" | Out-Null
    Push-Verified (Join-Path $Root 'deploy\xiaozhi.conf') '/data/xiaozhi/xiaozhi.conf.new'
    Adb-Call shell 'mv /data/xiaozhi/xiaozhi.conf.new /data/xiaozhi/xiaozhi.conf; chmod 644 /data/xiaozhi/xiaozhi.conf; sync' | Out-Null
    Write-Host "  overwrote config (backup .bak-$stamp)"
  } else {
    Write-Host '  keep existing /data/xiaozhi/xiaozhi.conf (use -ForceConfig only for a deliberate reset)'
  }
}

# ---------- webui ----------
if ($Mode -in @('webui', 'all')) {
  Write-Host "[webui] xiaozhi companion console 0.2.3-dingdong.1 (no X1 run-mode switch)"
  $WebUi = Join-Path $Root 'webui\build\dingdong_webui.stripped'
  $webConf = Join-Path $Root "webui\deploy\webui.conf"
  Get-WebUiToken $webConf | Out-Null
  if (-not (Test-Path -LiteralPath $WebUi)) { throw "stripped webui not found: $WebUi (build webui and run scripts\strip.sh)" }
  Adb-Call shell 'mkdir -p /data/xiaozhi/webui/www' | Out-Null
  Push-Verified $WebUi '/data/xiaozhi/webui/dingdong_webui.new'
  Adb-Call shell 'chmod 755 /data/xiaozhi/webui/dingdong_webui.new; mv -f /data/xiaozhi/webui/dingdong_webui.new /data/xiaozhi/webui/dingdong_webui; sync' | Out-Null
  if ((Remote-Size '/data/xiaozhi/webui/dingdong_webui') -ne (Get-Item -LiteralPath $WebUi).Length) { throw 'installed webui binary size mismatch' }
  foreach ($asset in @('index.html', 'app.js', 'style.css')) {
    Push-Verified (Join-Path $Root ("webui\www\" + $asset)) ('/data/xiaozhi/webui/www/' + $asset)
  }
  $webConfExists = ((Adb-Call shell 'if [ -f /data/xiaozhi/webui/webui.conf ]; then echo yes; else echo no; fi') | Select-Object -First 1).Trim()
  if ($webConfExists -eq 'no' -or $ForceConfig) {
    Push-Verified (Join-Path $Root 'webui\deploy\webui.conf') '/data/xiaozhi/webui/webui.conf.new'
    Adb-Call shell 'mv /data/xiaozhi/webui/webui.conf.new /data/xiaozhi/webui/webui.conf; chmod 644 /data/xiaozhi/webui/webui.conf; sync' | Out-Null
    Write-Host '  installed /data/xiaozhi/webui/webui.conf'
  } else {
    Write-Host '  keep existing /data/xiaozhi/webui/webui.conf'
  }
  Write-Host '  webui deployed (start/restart via boot_init or manual command; not overwriting xiaozhi.conf)'
}

# ---------- boot ----------
if ($Mode -in @('boot', 'all')) {
  Write-Host "[boot] scripts and /data/dingdong/factory/uart"
  $bootFiles = @(
    @('deploy\boot\uart', '/data/xiaozhi/uart.new'),
    @('deploy\boot\boot_init.sh', '/data/xiaozhi/boot_init.sh'),
    @('deploy\aux_route\aux_auto.sh', '/data/xiaozhi/aux_auto.sh.new'),
    @('deploy\xiaozhi-start.sh', '/data/xiaozhi/xiaozhi-start.sh'),
    @('deploy\xiaozhi-stop.sh', '/data/xiaozhi/xiaozhi-stop.sh'),
    @('deploy\xiaozhi-restart.sh', '/data/xiaozhi/xiaozhi-restart.sh')
  )
  foreach ($pair in $bootFiles) {
    Push-Verified (Join-Path $Root $pair[0]) $pair[1]
  }
  Adb-Call shell 'chmod 755 /data/xiaozhi/uart.new /data/xiaozhi/boot_init.sh /data/xiaozhi/aux_auto.sh.new /data/xiaozhi/xiaozhi-start.sh /data/xiaozhi/xiaozhi-stop.sh /data/xiaozhi/xiaozhi-restart.sh; mv -f /data/xiaozhi/aux_auto.sh.new /data/xiaozhi/aux_auto.sh; sync' | Out-Null
  # 只备份一次真正的旧钩子；新机可能原本没有uart（无需备份），已安装本仓库钩子时也不重复备份。
  $uartTemplate = Join-Path $Root 'deploy\boot\uart'
  $uartTemplateSha = (Get-FileHash -LiteralPath $uartTemplate -Algorithm SHA256).Hash
  $hadOriginalUart = $false
  $uartExists = ((Adb-Call shell 'if [ -f /data/dingdong/factory/uart ]; then echo yes; else echo no; fi') | Select-Object -First 1).Trim()
  $backupExists = ((Adb-Call shell 'if [ -f /data/dingdong/factory/uart.before-xiaozhi ]; then echo yes; else echo no; fi') | Select-Object -First 1).Trim()
  if ($backupExists -eq 'yes') {
    $hadOriginalUart = $true
  } elseif ($uartExists -eq 'yes') {
    # 原厂文件恰好与模板同大小也必须备份；内容相同才是已安装的本仓库钩子。
    $currentUartSha = Get-RemoteSha256 '/data/dingdong/factory/uart'
    if ($currentUartSha -ne $uartTemplateSha) {
      Adb-Call shell 'cp -a /data/dingdong/factory/uart /data/dingdong/factory/uart.before-xiaozhi' | Out-Null
      if ((Get-RemoteSha256 '/data/dingdong/factory/uart.before-xiaozhi') -ne $currentUartSha) {
        throw 'uart backup content verification failed; abort before replacing hook'
      }
      $hadOriginalUart = $true
    }
  }
  Adb-Call shell 'mv -f /data/xiaozhi/uart.new /data/dingdong/factory/uart; chmod 755 /data/dingdong/factory/uart; sync' | Out-Null
  $gotSha = Get-RemoteSha256 '/data/dingdong/factory/uart'
  if ($gotSha -ne $uartTemplateSha) { throw "installed uart hash mismatch: $gotSha != $uartTemplateSha" }
  if ($hadOriginalUart -and (Remote-Size '/data/dingdong/factory/uart.before-xiaozhi') -le 0) { throw 'uart backup missing' }
  if ($hadOriginalUart) { Write-Host '  installed boot hooks (backup: /data/dingdong/factory/uart.before-xiaozhi)' }
  else { Write-Host '  installed boot hooks (no original uart needed backup)' }
}

if ($Reboot) {
  Write-Host '[reboot] syncing and rebooting device'
  Adb-Call shell 'sync; reboot' | Out-Null
}
Write-Host 'deploy done.'
