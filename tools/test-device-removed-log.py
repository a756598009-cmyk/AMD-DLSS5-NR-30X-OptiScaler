"""The log of a session that lost its device or crashed is still there after the next starts (Logger.cpp).

    python tools/test-device-removed-log.py <device_removed_log_smoke.exe> <OptiScaler.dll> <empty folder>

Nothing runs on the GPU: WARP and ID3D12Device5::RemoveDevice."""
import shutil, subprocess, sys
from pathlib import Path

exe, dll, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
out.mkdir(parents=True, exist_ok=True)
shutil.copy2(exe, out/'smoke.exe'), shutil.copy2(dll, out/'OptiScaler.dll')
(out/'OptiScaler.ini').write_text('[Upscalers]\nDx12Upscaler=fsr22\n[DlssNr]\nEnabled=false\n[Log]\nLogToFile=true\n'
                                  'LogLevel=2\nCreateDumps=true\n')
log, previous, crash = (out/f'OptiScaler{x}.log' for x in ('', '.previous', '.crash'))
for f in (log, previous, crash):
    f.unlink(missing_ok=True)
failed = []

def run(mode):
    r = subprocess.run([str(out/'smoke.exe'), mode], cwd=out, capture_output=True, text=True, timeout=60)
    print(f'{mode}: exit {r.returncode & 0xffffffff:#x}, log {log.stat().st_size} bytes;', ' | '.join(r.stdout.split('\n')))
    return log.read_bytes()

def ok(cond, what):
    print('  ok  ' if cond else '  FAIL', what)
    failed.extend([] if cond else [what])

same = lambda f, data: f.is_file() and f.read_bytes() == data
lost = run('remove')
for line in lost.decode(errors='replace').splitlines():
    if any(x in line for x in ('GetDeviceRemovedReason', 'LogBeforeRemoval')):
        print('     ', line)
ok(b'Device removed reason: ' in lost and len(lost) < 128*1024, 'a short log with the reason')
ok(b' s ago: feature ' in lost and b' was made ' in lost, 'the age of the device and the last features')
clean = run('clean')
ok(same(previous, lost) and same(crash, lost), 'the next start keeps it')
run('clean')
ok(same(previous, lost), 'a short clean log pushes nothing out')
log.write_bytes(clean + b'x\r\n'*50000)
long = log.read_bytes()
run('clean')
ok(same(previous, long) and same(crash, lost), 'a long clean log is the previous one, the lost device stays')
crashed = run('crash')
ok(b'Crash: exception C0000005' in crashed, 'the crash is in its log')
run('clean')
ok(same(crash, crashed), 'the crash replaces the lost device')
ok(sorted(p.name for p in out.glob('*.log')) == ['OptiScaler.crash.log', 'OptiScaler.log', 'OptiScaler.previous.log'], 'three logs, no more')
print('FAILED' if failed else 'ALL OK')
sys.exit(bool(failed))
