#!/usr/bin/env python3
"""Continue from an already-resident patched-LK fastboot session using the original backup."""
from __future__ import annotations
import argparse, hashlib, json, sys, time
from pathlib import Path
TOOLS_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path: sys.path.insert(0, str(TOOLS_DIR))
from provision.adb_host import HostAdb
from provision.backup import read_nvram, blank_nvram_sn, validate_backup
from provision.constants import *
from provision.image_builder import build_device_images
from provision.kernel_ubi import KernelUbiRewasher
from provision.payload import AppDeployer, DeviceValidator, build_payload
from provision.raw_lk import HardwareRawBackend, read_exact_backend

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--backup-run",required=True)
    ap.add_argument("--out",required=True)
    ap.add_argument("--run-id",required=True)
    ap.add_argument("--expected-wlan-mac",required=True)
    ap.add_argument("--wait-brom",action="store_true",help="wait for fresh BROM insertion instead of attaching resident LK")
    ap.add_argument("--reuse-raw-boot",action="store_true",help="raw NVRAM/bootstrap already written; wait for a normal power-cycle back into the same raw-bootstrap run_id")
    a=ap.parse_args()
    old=Path(a.backup_run).resolve(); out=Path(a.out).resolve()
    if out.exists(): raise SystemExit("out exists")
    out.mkdir(parents=True)
    report={"mode":"continue_existing_fastboot","run_id":a.run_id,"started":time.strftime("%Y-%m-%dT%H:%M:%S%z"),"state":"START","stages":[]}
    rp=out/"continue-report.json"
    def cp(state,**ev):
        report["state"]=state; report["stages"].append({"state":state,"time":time.strftime("%Y-%m-%dT%H:%M:%S%z"),**ev})
        rp.write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding="utf-8"); print(f"[{state}]",flush=True)
    try:
        backup=old/"backup.bin"; v=validate_backup(backup)
        if v["wlan_mac"].lower()!=a.expected_wlan_mac.lower(): raise RuntimeError("identity mismatch")
        report["backup"]={k:v[k] for k in ("sha256","md5","wlan_mac","profile")}
        print("原始备份校验通过",flush=True)
        payload=build_payload(REPO_ROOT,out/"app-payload.tar.gz")
        print(f"应用包 files={len(payload['files'])} bytes={payload['bytes']}",flush=True)
        imgs=build_device_images(backup,REPO_ROOT,out/"images",label="004",run_id=a.run_id)
        print("修订镜像生成完成 "+json.dumps(imgs["images"],ensure_ascii=False),flush=True)
        cp("IMAGES_READY")
        if a.reuse_raw_boot:
            print("等待已有 raw-bootstrap 重新上电上线（不需要 BROM，直接断电再正常上电）…",flush=True)
            adb=HostAdb(r"D:\adb\adb.exe")
            serial=adb.wait_marker(f"raw-bootstrap {a.run_id}",timeout=300)
            cp("ADB_READY",serial=serial)
            rw=KernelUbiRewasher(adb,TOOLS_DIR/"provision"/"vendor"/"ubi",out/"device-scripts")
            rw.push_payload(serial,a.run_id,out/"images"/"base.ubifs",out/"images"/"base.ubi")
            raw_health=rw.assess_raw(serial,a.run_id); report["raw_health"]=raw_health
            print("RAW_HEALTH "+json.dumps(raw_health,ensure_ascii=False),flush=True)
            if not raw_health.get("root") or not raw_health.get("adbd_safe", raw_health.get("adbd_tmpfs")):
                raise RuntimeError("unsafe raw adbd: refusing kernel rewrite")
            cp("KERNEL_REWASH_REQUESTED",serial=serial)
            print("开始强制内核 ubiupdatevol 重洗（停 syslog/socket + var/data mount units）…",flush=True)
            ev=rw.run(serial,a.run_id); report["kernel_rewash"]=ev
            print("KERNEL_REWASH_RESULT "+json.dumps(ev,ensure_ascii=False),flush=True)
            serial=ev["rebooted_serial"]
            cp("KERNEL_BASE_BOOTED",serial=serial,health=ev.get("kernel_health"))
            deployer=AppDeployer(adb,out/"app-payload.tar.gz",out/"app-payload.tar.gz.json",log=lambda s: print(s,flush=True))
            app=deployer.deploy(serial=serial,run_id=a.run_id,adb=adb,report=report,out_dir=out)
            report["app"]=app; cp("APP_DEPLOYED",evidence=app)
            validator=DeviceValidator(adb,log=lambda s: print(s,flush=True))
            for i in (1,2):
                serial=adb.reboot_and_wait(serial,f"kernel-base {a.run_id}",timeout=180)
                evv=validator.verify(serial=serial,run_id=a.run_id,adb=adb,report=report,boot_index=i)
                cp("COLD_BOOT_OK",boot=i,evidence=evv)
            report["finished"]=time.strftime("%Y-%m-%dT%H:%M:%S%z"); cp("DELIVERED",ok=True)
            print("FINAL_STATE=DELIVERED",flush=True); return 0
        if a.wait_brom:
            print("等待 BROM：请断电，按住音量+插入数据线…",flush=True)
        backend=HardwareRawBackend(str(TOOLS_DIR/"provision"/"vendor"/"lk"),out/"attach-existing.log",attach_existing=not a.wait_brom,fastboot_timeout=30)
        orig_nv=read_nvram(backup); patched,meta=blank_nvram_sn(orig_nv)
        report["sn_patch"]=meta
        print("裸写本机去 SN NVRAM…",flush=True)
        backend.erase("NVRAM"); backend.write(NVRAM_OFF,patched)
        if read_exact_backend(backend,NVRAM_OFF,NVRAM_SIZE)!=patched: raise RuntimeError("NVRAM readback mismatch")
        bootstrap=(out/"images"/"bootstrap_full.ubi").read_bytes()
        print("裸写修订引导 USRDATA（tmpfs-adbd 包装）…",flush=True)
        backend.erase("USRDATA"); backend.write(USRDATA_OFF,bootstrap)
        if read_exact_backend(backend,USRDATA_OFF,USRDATA_SIZE)!=bootstrap: raise RuntimeError("bootstrap readback mismatch")
        report["raw_bootstrap"]={"sha256":hashlib.sha256(bootstrap).hexdigest(),"raw_readback_equal":True,"authoritative":False}
        cp("RAW_WRITTEN",note="bootstrap only")
        backend.reboot(); backend.close()
        adb=HostAdb(r"D:\adb\adb.exe")
        serial=adb.wait_marker(f"raw-bootstrap {a.run_id}",timeout=180)
        cp("ADB_READY",serial=serial)
        rw=KernelUbiRewasher(adb,TOOLS_DIR/"provision"/"vendor"/"ubi",out/"device-scripts")
        raw_health=rw.assess_raw(serial,a.run_id); report["raw_health"]=raw_health
        print("RAW_HEALTH "+json.dumps(raw_health,ensure_ascii=False),flush=True)
        if not raw_health.get("root") or not raw_health.get("adbd_safe", raw_health.get("adbd_tmpfs")):
            raise RuntimeError("unsafe raw adbd: refusing kernel rewrite")
        rw.push_payload(serial,a.run_id,out/"images"/"base.ubifs",out/"images"/"base.ubi")
        cp("KERNEL_REWASH_REQUESTED",serial=serial)
        print("开始强制内核 ubiupdatevol 重洗…",flush=True)
        ev=rw.run(serial,a.run_id); report["kernel_rewash"]=ev
        print("KERNEL_REWASH_RESULT "+json.dumps(ev,ensure_ascii=False),flush=True)
        serial=ev["rebooted_serial"]
        cp("KERNEL_BASE_BOOTED",serial=serial,health=ev.get("kernel_health"))
        deployer=AppDeployer(adb,out/"app-payload.tar.gz",out/"app-payload.tar.gz.json",log=lambda s: print(s,flush=True))
        app=deployer.deploy(serial=serial,run_id=a.run_id,adb=adb,report=report,out_dir=out)
        report["app"]=app; cp("APP_DEPLOYED",evidence=app)
        validator=DeviceValidator(adb,log=lambda s: print(s,flush=True))
        for i in (1,2):
            serial=adb.reboot_and_wait(serial,f"kernel-base {a.run_id}",timeout=180)
            evv=validator.verify(serial=serial,run_id=a.run_id,adb=adb,report=report,boot_index=i)
            cp("COLD_BOOT_OK",boot=i,evidence=evv)
        report["finished"]=time.strftime("%Y-%m-%dT%H:%M:%S%z"); cp("DELIVERED",ok=True)
        print("FINAL_STATE=DELIVERED",flush=True); return 0
    except Exception as e:
        report["error"]={"type":type(e).__name__,"message":str(e)}; report["finished"]=time.strftime("%Y-%m-%dT%H:%M:%S%z")
        try: cp(report["state"]+"_ERROR",error=report["error"])
        except Exception: pass
        print(f"CONTINUE_FAILED: {type(e).__name__}: {e}",flush=True); return 2
if __name__=="__main__": raise SystemExit(main())
