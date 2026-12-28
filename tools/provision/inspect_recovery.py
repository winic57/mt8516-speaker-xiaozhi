#!/usr/bin/env python3
"""Read-only BROM/LK inspection after a failed recovery: compare whole chip to original backup."""
from __future__ import annotations
import argparse, hashlib, json, sys, time
from pathlib import Path
TOOLS_DIR = Path(__file__).resolve().parent.parent
if str(TOOLS_DIR) not in sys.path: sys.path.insert(0, str(TOOLS_DIR))
from provision.constants import RUNTIME_PARTS, NAND_SIZE
from provision.raw_lk import HardwareRawBackend, read_exact_backend

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--run-dir",required=True)
    ap.add_argument("--boot-timeout",type=int,default=300)
    ap.add_argument("--fastboot-timeout",type=int,default=120)
    a=ap.parse_args(); run=Path(a.run_dir).resolve(); backup=run/"backup.bin"
    vendor=TOOLS_DIR/"provision"/"vendor"/"lk"
    out=run/f"post-recovery-inspect-{time.strftime('%Y%m%d-%H%M%S')}.bin"
    report_path=out.with_suffix(".json")
    rep={"operation":"read_only_full_compare","state":"WAITING_BROM","backup":str(backup)}
    def save(): report_path.write_text(json.dumps(rep,ensure_ascii=False,indent=2),encoding="utf-8")
    save(); print("等待 BROM：请给设备断电，按住音量+插入数据线。脚本只读，不写入。",flush=True)
    try:
        be=HardwareRawBackend(str(vendor),out.with_suffix(".brom.log"),boot_timeout=a.boot_timeout,fastboot_timeout=a.fastboot_timeout)
        rep["state"]="READING_CURRENT_CHIP"; save()
        print("补丁 LK 已就绪，只读整片到临时恢复核对文件…",flush=True)
        cur=hashlib.sha256(); orig=hashlib.sha256(); diffs=[]
        with backup.open("rb") as bf, out.open("wb") as cf:
            done=0
            while done<NAND_SIZE:
                n=min(0x8000,NAND_SIZE-done)
                got=read_exact_backend(be,done,n)
                exp=bf.read(n)
                if len(exp)!=n or len(got)!=n: raise RuntimeError("short read")
                cf.write(got); cur.update(got); orig.update(exp)
                if got!=exp:
                    # record runs of differing bytes in this 32KiB chunk
                    if not diffs or done>diffs[-1]["end"]+1:
                        diffs.append({"start":done,"end":done+n-1})
                    else: diffs[-1]["end"]=done+n-1
                done+=n
                if done%(16*0x400000)==0: print(f"  read {done}/{NAND_SIZE}",flush=True)
            cf.flush()
        be.close()
        rep.update({"state":"INSPECT_OK","current_sha256":cur.hexdigest(),"backup_sha256":orig.hexdigest(),
                    "identical":cur.hexdigest()==orig.hexdigest(),"diff_ranges":diffs,"current_file":str(out)})
        rep["partition_diff_bytes"]={}
        with backup.open("rb") as bf, out.open("rb") as cf:
            for p in RUNTIME_PARTS:
                bf.seek(p.offset); cf.seek(p.offset); left=p.size; cnt=0
                while left:
                    k=min(left,1<<20); x=bf.read(k); y=cf.read(k); cnt+=sum(1 for u,v in zip(x,y) if u!=v); left-=k
                rep["partition_diff_bytes"][p.name]=cnt
        rep["finished"]=time.strftime("%Y-%m-%dT%H:%M:%S%z"); save()
        print(f"INSPECT_OK identical={rep['identical']} diff_ranges={diffs[:12]}",flush=True)
        print("partition_diff_bytes="+json.dumps(rep["partition_diff_bytes"],ensure_ascii=False),flush=True)
        return 0
    except Exception as e:
        rep.update({"state":"INSPECT_FAILED","error":f"{type(e).__name__}: {e}"}); save()
        print("INSPECT_FAILED: "+rep["error"],flush=True); return 2
if __name__=="__main__": raise SystemExit(main())
