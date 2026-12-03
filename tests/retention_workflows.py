"""Exercise the installed CLI contract and restart the production transaction code after a hard exit."""
import hashlib
import json
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import time
import uuid

CONFIG_ID = "51111111-1111-4111-8111-111111111111"
CLI, SEVEN_ZIP, CRASH = map(lambda arg: str(Path(arg).resolve()), sys.argv[1:4])


def command(profile, *args, expected=0):
    process = subprocess.run([CLI, "--data-dir", str(profile), "--no-network", "--json", *args],
                             capture_output=True, encoding="utf-8", timeout=60)
    assert process.returncode == expected, (args, process.returncode, process.stdout, process.stderr)
    return json.loads(process.stdout)["data"]


def fixture(root, mode, count, fmt="7z"):
    world = root / "server" / "world"
    world.mkdir(parents=True)
    (root / "config").mkdir()
    (root / "config/config.ini").write_text(
        f"[Config1]\nConfigName=Retention\nConfigId={CONFIG_ID}\nSavePath={(root/'server').as_posix()}\n"
        f"WorldData=\nworld\nWorld\n*\nBackupPath={(root/'archives').as_posix()}\n"
        f"ZipProgram={Path(SEVEN_ZIP).as_posix()}\nZipFormat={fmt}\nZipLevel=1\n"
        f"ZipMethod={'Deflate' if fmt=='zip' else 'LZMA2'}\nCpuThreads=1\nKeepCount={count}\nSmartBackup={mode}\n"
        "MaxSmartBackups=0\nSkipIfUnchanged=1\nUseLowPriority=0\n", encoding="utf-8")
    return world


def capture(root, label):
    data = command(root, "backup", "--config", CONFIG_ID, "--world", "world", "--comment", label)
    result = Path(data["archivePath"])
    assert result.is_file(), data
    return result


def verify(root, archive, expected=0):
    return command(root, "verify", "--config", CONFIG_ID, "--world", "world", "--backup", str(archive), expected=expected)


def run(root, *args, expected=0):
    return command(root, "retention", "run", "--config", CONFIG_ID, *args, expected=expected)["sources"][0]


def snapshot(world):
    return {f.relative_to(world).as_posix(): hashlib.sha256(f.read_bytes()).hexdigest()
            for f in world.rglob("*") if f.is_file()}


def smart_pair(root, fmt="7z"):
    world = fixture(root, 2, 1, fmt)
    (world / "level.dat").write_bytes(b"before")
    (world / "deleted").write_bytes(b"gone")
    (world / "region").mkdir()
    (world / "region/r.0.0.mca").write_bytes(b"region"*8192)
    first = capture(root, "base")
    (world / "deleted").unlink()
    (world / "level.dat").write_bytes(b"second snapshot")
    (world / "added").write_bytes(b"new")
    second = capture(root, "tail")
    assert "[Smart]" in second.name and first.exists()
    assert verify(root, second)["checkedArchiveCount"] == 2
    return world, first, second


def restore_latest(root, world, expected):
    (world / "level.dat").write_bytes(b"dirty")
    command(root,"restore","--config",CONFIG_ID,"--world","world","--latest","--confirm")
    assert snapshot(world) == expected


def test_smart(root, fmt):
    world, first, second = smart_pair(root, fmt)
    expected = snapshot(world)
    before = snapshot(root / "archives")
    row = run(root, "--compact", "--goal", "count", "--dry-run")
    assert row.get("promote") == second.name and snapshot(root/"archives") == before, row
    restore_latest(root, world, expected)
    row = run(root, "--compact", "--goal", "count", "--confirm")
    assert row["rewrittenCount"] == 1 and row["deletedCount"] == 1 and not first.exists(), row
    restore_latest(root, world, expected)


def test_space_first(root):
    world,base,smart=smart_pair(root)
    expected=snapshot(world)
    cfg=root/"config/config.ini"
    cfg.write_text(cfg.read_text(encoding="utf-8").replace("ZipMethod=LZMA2","ZipMethod=Copy")
                   .replace("ZipLevel=1","ZipLevel=0"),encoding="utf-8")
    row=run(root,"--compact","--confirm")
    assert row["status"]=="no_space_benefit" and base.exists() and smart.exists(),row
    row=run(root,"--compact","--goal","count","--confirm")
    assert row["netReleasedBytes"]<0 and row["rewrittenCount"]==1,row
    restore_latest(root,world,expected)


def test_full(root, damage=False, cloud=False):
    world=fixture(root,1,2)
    level=world/"level.dat"
    level.write_bytes(b"A")
    a=capture(root,"A")
    level.write_bytes(b"version B")
    b=capture(root,"B")
    if damage:
        b.write_bytes(b"corrupt")
    if cloud:
        history=root/"data/history.json"
        entries=json.loads(history.read_text(encoding="utf-8"))
        entries[0].update(IsCloudArchived=True,CloudArchiveRemotePath="remote:old.7z")
        history.write_text(json.dumps(entries),encoding="utf-8")
    os.utime(a,(a.stat().st_atime,b.stat().st_mtime+3600))
    level.write_bytes(b"version C plus extra data")
    c=capture(root,"C")
    verify(root,c)
    assert a.exists() == damage and b.exists()
    if damage:
        verify(root,a)
        verify(root,b,6)
        row=run(root,"--dry-run")
        assert row["healthyCount"] == 2 and row["reasons"][b.name] == "verification_failed"
    if cloud:
        rows=command(root,"history","list","--config",CONFIG_ID,"--world","world")["history"]
        assert any(e["backupFile"]==a.name and e["cloudArchived"] for e in rows)


def test_restart(root, phase):
    world, base, smart=smart_pair(root)
    expected=snapshot(world)
    crashed=subprocess.run([CRASH,str(root),phase],capture_output=True,timeout=60)
    assert crashed.returncode==73,(phase,crashed)
    for _ in range(2):
        command(root,"verify","--config",CONFIG_ID,"--world","world","--latest")
    published=phase in {"published","history_committed","reclaiming"}
    assert base.exists()!=published and smart.exists()!=published, phase
    restore_latest(root,world,expected)
    assert not list((root/"archives/world").glob(".minebackup-retention*"))


def test_lost_replacement(root):
    _, _, smart = smart_pair(root)
    stopped = subprocess.run([CRASH, str(root), "published"], timeout=60)
    assert stopped.returncode == 73
    replacement = smart.with_name(smart.name.replace("[Smart]", "[Full]"))
    replacement.unlink()
    command(root, "verify", "--config", CONFIG_ID, "--world", "world", "--latest", expected=4)
    store = root / "archives/world"
    assert (store / ".minebackup-retention.json").exists()
    assert any(f.is_file() for f in store.glob(".minebackup-retention-*/old-*"))


def test_backlog(root):
    world=fixture(root,1,0)
    for i in range(12):
        (world/"level.dat").write_bytes(bytes([i])*(i+1))
        capture(root,str(i))
    cfg=root/"config/config.ini"
    cfg.write_text(cfg.read_text(encoding="utf-8").replace("KeepCount=0","KeepCount=1"),encoding="utf-8")
    job_id=str(uuid.uuid4())
    stages=[{"stageId":str(uuid.uuid4()),"name":"Backup","steps":[{
        "stepId":str(uuid.uuid4()),"name":"Capture","type":"backup",
        "target":{"configId":CONFIG_ID,"worldPath":"world"}}]} for _ in range(2)]
    (root/"config/jobs.json").write_text(json.dumps({"schemaVersion":1,
        "jobs":[{"jobId":job_id,"name":"Retention budget","stages":stages}]}),encoding="utf-8")
    command(root,"job","run","--job",job_id)
    assert len(list((root/"archives/world").glob("*.7z")))==4
    command(root,"backup","--config",CONFIG_ID,"--world","world")
    assert len(list((root/"archives/world").glob("*.7z")))==1


def test_serve(root):
    world=fixture(root,1,0)
    for i in range(3):
        (world/"level.dat").write_bytes(bytes([i])*(i+1))
        capture(root,str(i))
    cfg=root/"config/config.ini"
    cfg.write_text(cfg.read_text(encoding="utf-8").replace("KeepCount=0","KeepCount=1"),encoding="utf-8")
    serve=subprocess.Popen([CLI,"--data-dir",str(root),"--no-network","--json","serve"],
                           stdin=subprocess.DEVNULL,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try:
        deadline=time.monotonic()+60
        archives=root/"archives/world"
        # Observe background cleanup before probing status, which can take
        # the profile lock if the new server has not yet acquired it.
        while len(list(archives.glob("*.7z")))>1:
            assert serve.poll() is None,serve.communicate()
            assert time.monotonic()<deadline,"serve did not complete background retention"
            time.sleep(0.2)
        assert command(root,"serve","status")["role"]=="serve"
        preview=run(root,"--dry-run")
        assert preview["source"]=="world",preview
        rows=command(root,"retention","status","--config",CONFIG_ID)["sources"]
        assert rows[0]["deletedCount"]==2 and rows[0]["status"]=="complete",rows
    finally:
        if serve.poll() is None:
            try:
                command(root,"serve","stop")
                serve.wait(timeout=10)
            finally:
                if serve.poll() is None:
                    serve.kill()
                    serve.wait()


def test_deep_chain(root):
    world=fixture(root,2,5)
    for i in range(14):
        (world/"level.dat").write_bytes(bytes([i])*(i+1))
        capture(root,str(i))
    row=run(root,"--dry-run")
    assert row["directoryScans"]==1 and row["checkedArchives"]==14, row
    assert row["verificationCacheHits"]>=10 and row["healthyCount"]==5, row
    assert not row["candidates"]
    print("Deep chain: 14 archives, one inventory scan,",row["verificationCacheHits"],"verification cache hits",flush=True)


def test_many_archives(root):
    import shutil
    world=fixture(root,1,2)
    (world/"level.dat").write_bytes(b"bulk inventory")
    template=capture(root,"base")
    history=root/"data/history.json"
    rows=json.loads(history.read_text(encoding="utf-8"))
    records=root/"archives/_metadata/world/records"
    original=json.loads((records/(template.name+".json")).read_text(encoding="utf-8"))
    for index in range(256):
        name=f"[Full]-inventory-{index}.7z"
        shutil.copyfile(template,template.with_name(name))
        (records/(name+".json")).write_text(json.dumps(dict(original,ArchiveFileName=name,BasedOnFullBackup=name)),encoding="utf-8")
        rows.append(dict(rows[0],FileName=name))
    history.write_text(json.dumps(rows),encoding="utf-8")
    row=run(root,"--dry-run")
    assert row["directoryScans"]==1 and len(row["candidates"])==254,row
    print("Large inventory: 257 archives,",len(row["candidates"]),"eligible in one scan",flush=True)


def test_source_isolation(root):
    first=fixture(root,1,0)
    second=fixture(root/"other",1,0)
    cfg=root/"config/config.ini"
    other=(root/"other/config/config.ini").read_text(encoding="utf-8")
    with cfg.open("a",encoding="utf-8") as out:
        out.write(other.replace("[Config1]","[Config2]").replace(f"ConfigId={CONFIG_ID}","ConfigId=other"))
    (first/"level.dat").write_bytes(b"first")
    old=capture(root,"one")
    (first/"level.dat").write_bytes(b"second")
    capture(root,"two")
    for i in range(3):
        (second/"level.dat").write_bytes(bytes([i])*(i+1))
        command(root,"backup","--config","other","--world","world")
    record=root/"archives/_metadata/world/records"/(old.name+".json")
    saved=record.read_bytes()
    record.write_bytes(b"broken record")
    cfg.write_text(cfg.read_text(encoding="utf-8").replace("KeepCount=0","KeepCount=1"),encoding="utf-8")
    command(root,"backup","--config","other","--world","world")
    assert len(list((root/"other/archives/world").glob("*.7z")))==1
    for _ in range(2):
        status=command(root,"retention","status","--config",CONFIG_ID)["sources"][0]
        assert status["status"]=="failed" and status["failures"]==1,status
        command(root,"backup","--config","other","--world","world")
    state=next(f for f in (root/"state/retention").glob("*.json")
               if json.loads(f.read_text(encoding="utf-8")).get("report",{}).get("status")=="failed")
    for failures in (2,3):
        held=json.loads(state.read_text(encoding="utf-8"))
        assert 0<held["retryAt"]-int(time.time())<=(60 if failures==2 else 300)
        held["retryAt"]=0
        state.write_text(json.dumps(held),encoding="utf-8")
        command(root,"backup","--config","other","--world","world")
        assert command(root,"retention","status","--config",CONFIG_ID)["sources"][0]["failures"]==failures
    command(root,"backup","--config","other","--world","world")
    assert command(root,"retention","status","--config",CONFIG_ID)["sources"][0]["failures"]==3
    record.write_bytes(saved)
    assert run(root,"--confirm")["deletedCount"]==1


def test_rclone(root, rclone):
    world=fixture(root,1,1)
    remote=root/"remote"
    remote.mkdir()
    conf=root/"rclone.conf"
    conf.write_text("[retentionlocal]\ntype = alias\nremote = "+remote.as_posix()+"\n",encoding="utf-8")
    env=dict(os.environ,RCLONE_CONFIG=str(conf))
    with (root/"config/config.ini").open("a",encoding="utf-8") as cfg:
        cfg.write(f"CloudSyncEnabled=1\nCloudSyncMode=1\nCloudSyncHistoryAfterUpload=1\nRclonePath={rclone}\nRcloneRemotePath=retentionlocal:backups\n")
    for i in range(2):
        (world/"level.dat").write_bytes(b"local payload"*(i+1))
        result=subprocess.run([CLI,"--data-dir",str(root),"--json","backup","--config",CONFIG_ID,"--world","world","--comment",str(i)],
                              capture_output=True,encoding="utf-8",timeout=60,env=env)
        assert result.returncode==0,result.stdout
        archive=Path(json.loads(result.stdout)["data"]["archivePath"])
        if i==0:
            old=archive
            digest=hashlib.sha256(old.read_bytes()).digest()
    rows=json.loads((root/"data/history.json").read_text(encoding="utf-8"))
    row=next(e for e in rows if e["FileName"]==old.name)
    assert row["IsCloudArchived"] and not old.exists()
    subprocess.run([rclone,"copyto",row["CloudArchiveRemotePath"],str(old)],check=True,timeout=60,env=env)
    assert hashlib.sha256(old.read_bytes()).digest()==digest
    verify(root,old)


if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="mb-retention-") as directory:
        root=Path(directory).resolve()
        if len(sys.argv)>4:
            test_rclone(root,sys.argv[4])
            sys.exit(0)
        test_source_isolation(root/"isolation")
        test_deep_chain(root/"deep")
        test_many_archives(root/"bulk")
        for fmt in ("7z","zip"):
            test_smart(root/fmt,fmt)
        test_space_first(root/"space-first")
        test_full(root/"time")
        test_full(root/"corrupt",damage=True)
        test_full(root/"cloud",cloud=True)
        test_backlog(root/"backlog")
        test_serve(root/"serve")
        test_lost_replacement(root/"lost")
        world,base,smart=smart_pair(root/"no-space")
        subprocess.run([CRASH,str(root/"no-space"),"yield"],check=True,timeout=15)
        refused=subprocess.run([CRASH,str(root/"no-space"),"low-space"],capture_output=True,timeout=60)
        assert refused.returncode==7 and b"Insufficient workspace" in refused.stderr,refused
        assert base.exists() and smart.exists() and verify(root/"no-space",smart)["checkedArchiveCount"]==2
        for phase in ("preparing","prepared","quarantined","archive_installed","metadata_installed","published","history_committed","reclaiming"):
            test_restart(root/phase,phase)
