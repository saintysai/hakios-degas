#!/usr/bin/env python3
"""Offline QEMU Run 8I regression proof (ALL 25 Run 8G gates + 5 NEW Run 8I gates = 30/30 gates):
1..25: All Run 8G hardware/kernel/userland/APFS/boot_b unpack gates upgraded to Run 8I SHA-256s
       (including all 6 Run 8I userland files + inject.conf mode/size/SHA-256 verification).
26: Zero dyld / code-signature errors (no unnest filter workaround needed).
27: NEW Run 8I Gate — Zero `triggered unnest of range` false-positive console spam (vm_shared_region.c fix).
28: NEW Run 8I Gate — Zero `host_statistics64() count is larger than expected` warnings (host.c count=104 fix).
29: NEW Run 8I Gate — Zero `mobileactivationd` / `safetyalertsd` NSInvalidArgumentException crashes, AND
    `libhakios-quiesce.dylib` quiesces `bluetoothd` / `safetyalertsd` / `spaceattributiond` cleanly with 0 respawn loop.
30: NEW Run 8I Gate — Quiesce telemetry lines (`mtk-cpufreq: [quiesce 1/2..2/2]` and `mtk-disp: [quiesce] fb_nc=1 ...`)
    fire cleanly on `loader_return` at the tail of QEMU ramoops.
"""
import gzip, hashlib, json, os, plistlib, re, socket, struct, subprocess as sp, sys, threading, time, zlib
from pathlib import Path

ROOT = Path('/home/boxd/HakiOS-degas')
CACHE = ROOT / 'work/m1-tools-01'
Q = CACHE / 'root/usr'
E = CACHE / 'efi2/root/usr'
BIOS = E / 'share/qemu-efi-aarch64/QEMU_EFI.fd'
WORK = ROOT / 'work/degas-hw-boot-10c'
BOOTIMG_WORK = ROOT / 'work/degas-hakios-bootimg-10c'
LOADER = WORK / 'loader/degas_xnu_loader_ios27_qemu_nouart.efi'
OUTDIR = WORK / 'qemu-proof'
PAYLOAD = OUTDIR / 'payload-run10c-qemu.bin'
SYSTEM = OUTDIR / 'system27-prune-metal.apfs'
BOOT_ROOT_APFS = WORK / 'boot-root-degas-ios27.apfs'
MTK_UFS_C = WORK / 'xnu-12377-degas-hw/bsd/dev/board/mtk_ufs.c'
FLAT_MANIFEST = BOOTIMG_WORK / 'degas_hakios_flat.manifest.json'
BOOTB_IMG = BOOTIMG_WORK / 'boot_b_degas_hakios_os305_run10c.img'
PAYLOAD_BASE = 0xF0000000
PERSISTENT_RAM_SIG = 0x43474244

LOADER_LIVE_VA = 0xfffffff007d3d360
KERNEL_MH_VA = 0xFFFFFFF007004000
LOADER_LIVE_DELTA = LOADER_LIVE_VA - KERNEL_MH_VA  # 0x00d2d360
LOADER_LIVE_STOP_OFF = 0x48

EXPECTED_KERNEL_SIZE = 19064240
EXPECTED_KERNEL_SHA256 = '26000d0ba7369e2e183cd93d4a978df62a6edb4583f7ad3486050cde4b71fc20'
EXPECTED_RAMDISK_SHA256 = '8060cc4e1d5b4cd0fef995a6d251f9dd83e82df2693ac2bee91cbad472d80f48'
EXPECTED_EFI_SHA256 = '30afee6e345ee7592793dcfe0f95fc6619e07c742912f3566a1ba7d03072e90f'
EXPECTED_XNUP_SHA256 = '1740d57c5a36d686cd599817582249677ec841e002050a75bc24444ec63777d0'
EXPECTED_BOOTB_SHA256 = 'db1dddc98d6cae4f89dd6f16c6ccd660eeb152a3dafcd2b26a099c4acb341586'
EXPECTED_MTK_UFS_SHA256 = '30fab6c6674fbb2c036ee0a42164616477077555ae950597875c9356d3ebdc3e'
EXPECTED_HW_CMDLINE = (
    'cpus=8 rd=md0 root_apfs=ufs_darwin mtk_ufs=1 mtk_buttons=1 mtk_touch=1 mtk_mali=3 mtk_mali_opp=20 mtk_mali_async=1 mtk_mali_idle_ms=250 mtk_cpufreq=3 mtk_wifi=1 gpu=1 metal=1 poster_collections=1 fb_filter=0 fb_calm_hz=60 arcturus_hud=0 backlight=2 bl_backend=soft launchd_unsecure_cache=1 bigcore=1 serial=0 debug=0x8'
)

sys.path.insert(0, str(ROOT / 'upstream/darwin27/tools/apfs'))
import apfs


def verify_apfs_gate3():
    c = apfs.Container(str(BOOT_ROOT_APFS))
    vol = c.volumes()[0]
    expected = {
        '/hakios/lib/libhakiosair.dylib': (0o755, 13336208, '72851efc6b476dc9e9d0aaad5996232c87c8b547ec734a6b25fbfad6abb97267'),
        '/hakios/lib/HakiosMetal.bundle/HakiosMetal': (0o755, 385968, '36e8dffce809355c416c111630450b693e6e52d41a4269a67c73485dff8dc0dc'),
        '/hakios/lib/HakiosMetal.bundle/Info.plist': (0o644, 762, 'acd083167b11b33fd07bdef6d113189b493c2131b2ce93ecf47bea8055c4271b'),
        '/hakios/lib/libhakios-sb.dylib': (0o755, 141344, '9f254082b67d332670896d98960549317ed05f3b721bff0c0086e02b95fd0ce8'),
        '/hakios/lib/libhakios-mad.dylib': (0o755, 69392, '6400e5f4a05384bc602a75afeb96de22779c7937eb9a3137bc5a3f7ab3c807d6'),
        '/hakios/lib/libhakios-quiesce.dylib': (0o755, 50640, 'b547dc11bc9c4908111847815b7739dc5860c7c958895da2588626a20d3e2371'),
        '/hakios/etc/inject.conf': (0o644, 1774, '623a7c8ebaac8fc2c046809dfa44962c8a64f0d255b216657988bcf2e711a698'),
        '/hakios/bin/mali_air_smoke': (0o755, 70624, '130a7f4770628dc61952a1ddd8a1fa148e03ce616470329c6c20959b8fa09724'),
        '/hakios/lib/HakiosAudio.driver/Info.plist': (0o644, 1044, 'faa6455af02b4f2530ea4a8978749451411eba42e9dbebf6c73b85a794206efe'),
    }
    details = {}
    for path, (want_mode, want_sz, want_sha) in expected.items():
        res = vol.lookup(path)
        if res is None:
            return False, {'error': f'missing {path}'}
        ino_id = res[0] if isinstance(res, tuple) else res
        rec = vol.inode(ino_id)
        mode = rec.mode & 0o777
        data = vol.read_stream(rec.private_id, rec.size)
        sha = hashlib.sha256(data).hexdigest()
        ok = (mode == want_mode) and (len(data) == want_sz) and (sha == want_sha)
        if path.endswith('HakiosMetal.bundle/Info.plist'):
            pl = plistlib.loads(data)
            ok = ok and (
                pl.get('CFBundleExecutable') == 'HakiosMetal' and
                pl.get('CFBundleIdentifier') == 'com.hakios.metal.mali' and
                pl.get('NSPrincipalClass') == 'HakiosMetalDevice' and
                pl.get('MetalPluginClassName') == 'HakiosMetalDevice'
            )
        if path == '/hakios/etc/inject.conf':
            txt = data.decode('utf-8', errors='strict')
            ok = ok and (
                '/hakios/lib/libhakios-mad.dylib mobileactivationd\n' in txt and
                txt.count('/hakios/lib/libhakios-quiesce.dylib bluetoothd safetyalertsd spaceattributiond destinationd navd\n') == 1
            )
        details[path] = {'mode': f'0{mode:03o}', 'size': len(data), 'sha256': sha, 'ok': ok}
        if not ok:
            return False, details
    return True, details


def verify_budget_and_unpack_gate8():
    flat_m = json.loads(FLAT_MANIFEST.read_text(encoding='utf-8'))
    end_pa = int(flat_m['end_pa'], 16)
    img = BOOTB_IMG.read_bytes()
    bootb_sz = len(img)
    bootb_sha = hashlib.sha256(img).hexdigest()

    budget_ok = (
        end_pa < 0x47C80000 and
        end_pa < 0x46A00000 and
        bootb_sz <= 64 * 1024 * 1024 and
        bootb_sha == EXPECTED_BOOTB_SHA256 and
        all(flat_m['checks'].values())
    )

    unpack_ok = False
    unpack_details = {}
    try:
        assert img[:8] == b'ANDROID!'
        k_sz, rd_sz, _os_ver, hdr_sz = struct.unpack_from('<4I', img, 8)
        hdr_ver = struct.unpack_from('<I', img, 40)[0]
        assert hdr_ver == 4 and hdr_sz == 1584 and rd_sz == 0
        flat = gzip.decompress(img[4096:4096 + k_sz])
        hakios_off = 0x44600000 - 0x40000000
        magic, efi_sz, efi_crc, efi_rel = struct.unpack_from('<4sIII', flat, hakios_off)
        assert magic == b'HKB4'
        efi = flat[hakios_off + efi_rel : hakios_off + efi_rel + efi_sz]
        assert (zlib.crc32(efi) & 0xFFFFFFFF) == efi_crc
        efi_sha = hashlib.sha256(efi).hexdigest()
        assert efi_sha == EXPECTED_EFI_SHA256
        assert EXPECTED_HW_CMDLINE.encode() in efi

        gz_ref = (WORK / 'payload-degas-ios27.bin.gz').read_bytes()
        idx = efi.find(gz_ref)
        assert idx != -1
        xnup = gzip.decompress(efi[idx:idx + len(gz_ref)])
        xnup_sha = hashlib.sha256(xnup).hexdigest()
        assert xnup_sha == EXPECTED_XNUP_SHA256

        entries = {}
        off = 8
        while off + 24 <= len(xnup):
            name_raw, sz, _res = struct.unpack_from('<16sII', xnup, off)
            name = name_raw.split(b'\x00', 1)[0].decode()
            if not name:
                break
            entries[name] = xnup[off + 24 : off + 24 + sz]
            off += 24 + sz + ((-sz) % 16)

        kern_sha = hashlib.sha256(entries['kernel']).hexdigest()
        rd_sha = hashlib.sha256(entries['ramdisk']).hexdigest()
        cmd_str = entries['cmdline'].rstrip(b'\x00').decode()
        assert len(entries['kernel']) == EXPECTED_KERNEL_SIZE
        assert kern_sha == EXPECTED_KERNEL_SHA256
        assert rd_sha == EXPECTED_RAMDISK_SHA256
        assert hashlib.sha256(entries['identity']).hexdigest() == '5db5f94543d424b85e90685cfc0cea18cd3701f29fc6cc5ce872d10adb6b34b4'
        assert cmd_str == EXPECTED_HW_CMDLINE
        unpack_ok = True
        unpack_details = {
            'bootb_sha256': bootb_sha,
            'efi_sha256': efi_sha,
            'xnup_sha256': xnup_sha,
            'kernel_sha256': kern_sha,
            'ramdisk_sha256': rd_sha,
            'hw_cmdline': cmd_str,
        }
    except Exception as exc:
        unpack_details = {'error': str(exc)}

    return budget_ok, unpack_ok, {
        'flat_end_pa': hex(end_pa),
        'mb_kernel_ceiling_pa': '0x47c80000',
        'mapped_window_end_pa': '0x46a00000',
        'bootb_bytes': bootb_sz,
        'bootb_limit_bytes': 64 * 1024 * 1024,
        'unpack': unpack_details,
    }


def qmp_env():
    env = os.environ.copy()
    env['LD_LIBRARY_PATH'] = f"{Q / 'lib/x86_64-linux-gnu'}:{env.get('LD_LIBRARY_PATH', '')}".rstrip(':')
    return env


def qmp_req(p, execute, events, arguments=None):
    msg = {'execute': execute}
    if arguments is not None:
        msg['arguments'] = arguments
    p.stdin.write(json.dumps(msg) + '\n')
    p.stdin.flush()
    while True:
        line = p.stdout.readline()
        if not line:
            stderr_txt = p.stderr.read() if p.stderr else ''
            raise RuntimeError(f'QMP EOF during {execute}; stderr={stderr_txt!r}')
        obj = json.loads(line)
        if 'event' in obj:
            events.append(obj)
            continue
        if 'error' in obj:
            raise RuntimeError(f'QMP {execute} failed: {obj}')
        return obj.get('return')


def gdb_rsp_exchange(sock: socket.socket, payload: str) -> str:
    csum = sum(payload.encode('ascii')) & 0xFF
    pkt = f'${payload}#{csum:02x}'.encode('ascii')
    sock.sendall(pkt)
    buf = b''
    while True:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError(f'GDB RSP EOF waiting for reply to {payload!r}')
        buf += chunk
        idx = buf.find(b'$')
        if idx != -1:
            end = buf.find(b'#', idx)
            if end != -1 and len(buf) >= end + 3:
                sock.sendall(b'+')
                return buf[idx + 1 : end].decode('ascii', errors='replace')


def trigger_loader_return(p, events, gdb_sock_path: Path, kern_pa: int, tmp_check: Path) -> dict:
    loader_live_pa = kern_pa + LOADER_LIVE_DELTA
    stop_pa = loader_live_pa + LOADER_LIVE_STOP_OFF
    stop_va = LOADER_LIVE_VA + LOADER_LIVE_STOP_OFF

    qmp_req(p, 'stop', events)
    qmp_req(p, 'pmemsave', events, {'val': loader_live_pa, 'size': 88, 'filename': str(tmp_check)})
    pre = tmp_check.read_bytes()
    tmp_check.unlink(missing_ok=True)
    assert pre[0:8] == b'XNULIVE!', f'Unexpected loader_live.magic at {loader_live_pa:#x}: {pre[0:8]!r}'
    assert pre[80:88] == b'XNULIVE2', f'Unexpected loader_live.magic2 at {loader_live_pa + 0x50:#x}: {pre[80:88]!r}'

    gs = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    gs.settimeout(5.0)
    gs.connect(str(gdb_sock_path))
    try:
        # Drain initial stop banner if queued, or request status
        gs.sendall(b'+')
        rsp_phy = gdb_rsp_exchange(gs, 'Qqemu.PhyMemMode:1')
        if rsp_phy == 'OK':
            rd = gdb_rsp_exchange(gs, f'm{loader_live_pa:x},8')
            assert rd.lower() == b'XNULIVE!'.hex(), f'PhyMemMode read mismatch: {rd}'
            wr = gdb_rsp_exchange(gs, f'M{stop_pa:x},8:0100000000000000')
            assert wr == 'OK', f'PhyMemMode write failed: {wr}'
            mode_used = 'PhyMemMode'
        else:
            wr = gdb_rsp_exchange(gs, f'M{stop_va:x},8:0100000000000000')
            assert wr == 'OK', f'Virtual write failed: {wr}'
            mode_used = 'VirtMemMode'
        try:
            gdb_rsp_exchange(gs, 'D')
        except Exception:
            pass
    finally:
        gs.close()

    qmp_req(p, 'pmemsave', events, {'val': loader_live_pa, 'size': 88, 'filename': str(tmp_check)})
    post = tmp_check.read_bytes()
    tmp_check.unlink(missing_ok=True)
    stop_val = struct.unpack_from('<Q', post, LOADER_LIVE_STOP_OFF)[0]
    assert stop_val == 1, f'loader_live.stop verification failed: got {stop_val}'

    st = qmp_req(p, 'query-status', events)
    if not (isinstance(st, dict) and st.get('running')):
        qmp_req(p, 'cont', events)
    return {
        'loader_live_pa': hex(loader_live_pa),
        'stop_pa': hex(stop_pa),
        'mode_used': mode_used,
        'stop_val_verified': stop_val,
    }


def decode_ramoops_buf(raw: bytes):
    sig, start, size = struct.unpack_from('<III', raw, 0)
    cap = len(raw) - 12
    data = raw[12:]
    if sig != PERSISTENT_RAM_SIG:
        return sig, start, size, cap, ''
    if start > cap or size > cap or start > size:
        return sig, start, size, cap, f'<invalid header start={start} size={size} cap={cap}>'
    ordered = data[start:size] + data[0:start]
    return sig, start, size, cap, ordered.decode('utf-8', errors='replace')


def ppm_to_png_and_stats(ppm_path: Path, png_path: Path):
    raw = ppm_path.read_bytes()
    magic, size_line, maxval_line, pix = raw.split(b'\n', 3)
    assert magic == b'P6'
    w, h = map(int, size_line.split())
    stride = len(pix) // h
    rows = bytearray()
    non_black = 0
    color_pixels = 0
    sample_hash = hashlib.sha256()
    row_bytes = w * 3
    for y in range(h):
        row = pix[y * stride : y * stride + row_bytes]
        rows.append(0)
        rows.extend(row)
        if y % 8 == 0:
            sample_hash.update(row)
            for x in range(0, row_bytes, 24):
                r, g, b = row[x], row[x + 1], row[x + 2]
                if r or g or b:
                    non_black += 1
                    if max(r, g, b) - min(r, g, b) > 16:
                        color_pixels += 1

    def chunk(kind: bytes, body: bytes) -> bytes:
        c = kind + body
        return struct.pack('>I', len(body)) + c + struct.pack('>I', zlib.crc32(c) & 0xFFFFFFFF)

    ihdr = struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b'')
    png_path.write_bytes(png)
    return {
        'width': w, 'height': h, 'png_bytes': len(png),
        'sampled_non_black': non_black, 'sampled_color': color_pixels,
        'frame_hash': sample_hash.hexdigest()[:16],
    }


def main():
    mtk_ufs_sha = hashlib.sha256(MTK_UFS_C.read_bytes()).hexdigest()
    mtk_ufs_sha_ok = (mtk_ufs_sha == EXPECTED_MTK_UFS_SHA256)
    gate3_apfs_ok, gate3_apfs_details = verify_apfs_gate3()
    gate8_budget_ok, gate8_unpack_ok, gate8_details = verify_budget_and_unpack_gate8()

    serial_log = OUTDIR / 'run10c-qemu-serial.log'
    ramoops_bin = OUTDIR / 'run10c-qemu-ramoops.bin'
    ramoops_txt = OUTDIR / 'run10c-qemu-ramoops.txt'
    bootlogo_png = OUTDIR / 'run10c-bootlogo.png'
    applelogo_png = OUTDIR / 'run10c-applelogo.png'
    sock_path = Path(f'/tmp/run10c-qemu-console-{os.getpid()}.sock')
    gdb_sock_path = Path(f'/tmp/run10c-qemu-gdb-{os.getpid()}.sock')
    for f in (serial_log, sock_path, gdb_sock_path):
        if f.exists():
            f.unlink()

    cmd = [
        str(Q / 'bin/qemu-system-aarch64'), '-L', str(Q / 'share/qemu'),
        '-M', 'virt,gic-version=3', '-cpu', 'cortex-a76',
        '-smp', '8', '-m', '10G',
        '-accel', 'tcg,tb-size=384',
        '-display', 'none', '-nodefaults',
        '-no-user-config', '-nic', 'none', '-monitor', 'none', '-no-reboot', '-no-shutdown',
        '-S', '-qmp', 'stdio',
        '-gdb', f'unix:{gdb_sock_path},server=on,wait=off',
        '-bios', str(BIOS), '-kernel', str(LOADER),
        '-device', 'virtio-rng-pci',
        '-device', 'ramfb',
        '-chardev', f'socket,id=console,path={sock_path},server=on,wait=off,logfile={serial_log}',
        '-serial', 'chardev:console',
        '-device', f'loader,file={PAYLOAD.resolve()},addr=0x{PAYLOAD_BASE:x},force-raw=on',
        '-drive', f'file={SYSTEM.resolve()},format=raw,if=none,id=sysapfs,readonly=on',
        '-device', 'virtio-blk-pci,drive=sysapfs',
        '-drive', f'file={(OUTDIR / "degas_gpt_super_test.img").resolve()},format=raw,if=none,id=ufsgpt,readonly=on',
        '-device', 'virtio-blk-pci,drive=ufsgpt,logical_block_size=4096,physical_block_size=4096',
    ]

    t0 = time.monotonic()
    milestones = {}
    ramoops_pa = 0
    ramoops_sz = 0
    kern_pa = 0
    bootlogo_stats = None
    applelogo_stats = None
    loader_return_info = None
    serial_lines = []
    lock = threading.Lock()
    done_reason = 'timeout'

    def rec(name, detail=''):
        dt = round(time.monotonic() - t0, 2)
        milestones[name] = {'t_s': dt, 'detail': detail}
        print(f'[{dt:6.2f}s] MILESTONE {name}: {detail}', flush=True)

    with sp.Popen(cmd, stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.PIPE, text=True, env=qmp_env()) as p:
        con_sock = None
        try:
            greet = json.loads(p.stdout.readline())
            assert 'QMP' in greet, f'Unexpected QMP greeting: {greet}'
            events = []
            qmp_req(p, 'qmp_capabilities', events)

            for _ in range(50):
                if sock_path.exists():
                    break
                time.sleep(0.05)
            con_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            con_sock.connect(str(sock_path))
            con_sock.settimeout(0.5)

            def reader():
                buf = b''
                while True:
                    try:
                        chunk = con_sock.recv(4096)
                        if not chunk:
                            break
                        buf += chunk
                        while b'\n' in buf:
                            line_b, buf = buf.split(b'\n', 1)
                            line = line_b.decode('utf-8', errors='replace').rstrip('\r')
                            with lock:
                                serial_lines.append(line)
                    except socket.timeout:
                        if p.poll() is not None:
                            break
                    except OSError:
                        break

            rt = threading.Thread(target=reader, daemon=True)
            rt.start()

            qmp_req(p, 'cont', events)
            tmp_ram = OUTDIR / '.tmp_ramoops.bin'
            tmp_ppm = OUTDIR / '.tmp_fb.ppm'
            tmp_chk = OUTDIR / '.tmp_live.bin'
            last_poll = 0.0
            persist_pa = 0
            persist_sz = 0
            persist_info = {}
            persist_txt = ""
            seen_serial = 0
            all_ready_at = None
            core_ready_at = None
            return_triggered_at = None
            quiesce_tail_seen_at = None
            max_wait_s = 400.0

            while time.monotonic() - t0 < max_wait_s:
                if p.poll() is not None:
                    done_reason = f'qemu_exited_{p.returncode}'
                    break

                with lock:
                    new_lines = serial_lines[seen_serial:]
                    seen_serial = len(serial_lines)

                for ln in new_lines:
                    if 'DEGAS_WINDOW_OK' in ln:
                        mk = re.search(r'kern=([0-9a-fA-F]+)\.\.([0-9a-fA-F]+)', ln)
                        if mk:
                            kern_pa = int(mk.group(1), 16)
                    if 'DEGAS_BOOTLOGO_OK' in ln and 'bootlogo_drawn' not in milestones:
                        rec('bootlogo_drawn', ln)
                    if 'DEGAS_CMDLINE' in ln and 'cmdline' not in milestones:
                        rec('cmdline', ln)
                    if 'DEGAS_PRE_EBS' in ln and 'pre_ebs' not in milestones:
                        rec('pre_ebs', ln)
                        m = re.search(r'ramoops=([0-9a-fA-F]+)\+([0-9a-fA-F]+)', ln)
                        if m:
                            ramoops_pa = int(m.group(1), 16)
                            ramoops_sz = int(m.group(2), 16)
                        mp = re.search(r'persist=([0-9a-fA-F]+)\+([0-9a-fA-F]+)', ln)
                        if mp:
                            persist_pa = int(mp.group(1), 16)
                            persist_sz = int(mp.group(2), 16)

                if 'bootlogo_drawn' in milestones and 'bootlogo_captured' not in milestones and time.monotonic() - t0 > milestones['bootlogo_drawn']['t_s'] + 1.0:
                    qmp_req(p, 'screendump', events, {'filename': str(tmp_ppm)})
                    bootlogo_stats = ppm_to_png_and_stats(tmp_ppm, bootlogo_png)
                    tmp_ppm.unlink(missing_ok=True)
                    rec('bootlogo_captured', str(bootlogo_stats))

                now = time.monotonic()
                poll_interval = 0.5 if return_triggered_at is not None else 2.0
                if ramoops_pa and ramoops_sz and now - last_poll >= poll_interval:
                    last_poll = now
                    qmp_req(p, 'pmemsave', events, {'val': ramoops_pa, 'size': ramoops_sz, 'filename': str(tmp_ram)})
                    sig, start, sz, cap, txt = decode_ramoops_buf(tmp_ram.read_bytes())
                    if sig == PERSISTENT_RAM_SIG and sz > 0:
                        if 'ramoops_active' not in milestones and 'ramoops: console active' in txt:
                            rec('ramoops_active', f'sig=0x{sig:08x} size={sz}/{cap}')
                        if 'cpus_8_online' not in milestones and 'all 8 processors are running (RRRRRRRR)' in txt:
                            rec('cpus_8_online', 'all 8 processors are running (RRRRRRRR)')
                        if 'mtk_ufs_selftest' not in milestones and 'mtk-ufs: whitelist selftest PASS (21/21 checks)' in txt:
                            rec('mtk_ufs_selftest', 'mtk-ufs: whitelist selftest PASS (21/21 checks)')
                        if 'mtk_cpufreq_logged' not in milestones:
                            m_cf = re.search(r'mtk_cpufreq: .*', txt)
                            if m_cf:
                                rec('mtk_cpufreq_logged', m_cf.group(0))
                        if 'mtk_mali_mode3_start' not in milestones:
                            m_st = re.search(r'mtk-mali: starting Phase 3 Panthor bring-up \(mtk_mali=3,.*', txt)
                            if m_st:
                                rec('mtk_mali_mode3_start', m_st.group(0))
                        if 'mtk_mali_gate1_abort' not in milestones:
                            m_mali = re.search(r'mtk-mali: \[Gate 1\] GPUEB absent/not running.*', txt)
                            if m_mali:
                                rec('mtk_mali_gate1_abort', m_mali.group(0))
                        if 'metal_deferred_sw_fallback' not in milestones:
                            m_def = re.search(r'IOAcceleratorES: degas-mt6897 mtk_mali=3 metal=1: deferring MetalPluginName.*', txt)
                            if m_def:
                                rec('metal_deferred_sw_fallback', m_def.group(0))
                        if 'audio_plist_0644' not in milestones:
                            m_pl = re.search(r'-rw-r--r--\s+1\s+\d+\s+/hakios/lib/HakiosAudio\.driver/Info\.plist', txt)
                            if m_pl:
                                rec('audio_plist_0644', m_pl.group(0))
                        if 'apfs_63041' not in milestones and ('63308 files' in txt or '63041 files' in txt):
                            rec('apfs_63041', '63,308 files mounted (system27-prune-metal.apfs)')
                        if 'switch_root' not in milestones and 'vfs_switch_root : done shuffling mount points with error: 0' in txt:
                            rec('switch_root', 'kern.hakios_switch_root -> system27-prune.apfs OK')
                        if 'checks_38' not in milestones and '=== 38 checks, 0 failed ===' in txt:
                            rec('checks_38', '=== 38 checks, 0 failed ===')
                        if 'launchd_24B119' not in milestones and 'com.apple.xpc.launchd' in txt:
                            rec('launchd_24B119', 'launchd.darwin (24B119) started')
                        if 'fips_pass' not in milestones and 'all tests PASSED' in txt:
                            rec('fips_pass', 'fipspost_post: all tests PASSED')
                        if 'daemon_quiesced' not in milestones:
                            m_qz = re.search(r'hakios: quiesced (bluetoothd|safetyalertsd|spaceattributiond|destinationd|navd)\[\d+\]', txt)
                            if m_qz:
                                rec('daemon_quiesced', m_qz.group(0))
                        if 'audio_hal_loaded' not in milestones:
                            m_au = re.search(r'hakios: audio: the speaker is with the HAL.*', txt)
                            if m_au:
                                rec('audio_hal_loaded', m_au.group(0))
                        if 'backboardd_started' not in milestones and 'backboardd' in txt:
                            rec('backboardd_started', 'backboardd active')
                        if 'backboardd_input_ok' not in milestones:
                            m_in = re.search(r'hakios: input: touch screen service 0x[0-9a-fA-F]+, buttons 0x[0-9a-fA-F]+', txt)
                            if m_in:
                                rec('backboardd_input_ok', m_in.group(0))
                        if 'springboard_started' not in milestones and 'hakios: SpringBoard:' in txt:
                            rec('springboard_started', 'SpringBoard initialized')
                        if 'springboard_vibrancy_enabled' not in milestones:
                            m_vb = re.search(r'hakios: SpringBoard: Metal GPU draws, keeping vibrant/Liquid Glass views enabled', txt)
                            if m_vb:
                                rec('springboard_vibrancy_enabled', m_vb.group(0))
                        if 'posterboard_collections' not in milestones:
                            m_pb = re.search(r'hakios: PosterBoard: .*', txt)
                            if m_pb:
                                rec('posterboard_collections', m_pb.group(0))
                        if 'swap_1' not in milestones and 'MiniIOMobileFramebuffer: swap 1' in txt:
                            rec('swap_1', 'MiniIOMobileFramebuffer: swap 1 (Apple Logo!)')
                            qmp_req(p, 'screendump', events, {'filename': str(tmp_ppm)})
                            applelogo_stats = ppm_to_png_and_stats(tmp_ppm, applelogo_png)
                            tmp_ppm.unlink(missing_ok=True)
                            rec('applelogo_captured', str(applelogo_stats))
                        if 'quiesce_telemetry_cpufreq' not in milestones:
                            m_qc = re.search(r'mtk-cpufreq: \[quiesce 2/2\].*', txt)
                            if m_qc:
                                rec('quiesce_telemetry_cpufreq', m_qc.group(0))
                        if 'quiesce_telemetry_disp' not in milestones:
                            m_qd = re.search(r'mtk-disp: \[quiesce\] fb_nc=1 .*', txt)
                            if m_qd:
                                rec('quiesce_telemetry_disp', m_qd.group(0))

                        core_needed = (
                            'bootlogo_captured', 'ramoops_active', 'cpus_8_online',
                            'mtk_ufs_selftest', 'mtk_mali_mode3_start', 'mtk_mali_gate1_abort',
                            'metal_deferred_sw_fallback', 'audio_plist_0644', 'apfs_63041',
                            'switch_root', 'checks_38', 'launchd_24B119', 'fips_pass',
                            'daemon_quiesced', 'audio_hal_loaded', 'swap_1', 'backboardd_started',
                            'backboardd_input_ok', 'springboard_started',
                            'springboard_vibrancy_enabled',
                        )
                        if all(k in milestones for k in core_needed):
                            if core_ready_at is None:
                                core_ready_at = now
                                print(f'[{now - t0:6.2f}s] Core 20 milestones hit! Waiting for PosterBoard CollectionsPoster milestone...', flush=True)
                            if 'posterboard_collections' in milestones:
                                if all_ready_at is None:
                                    all_ready_at = now
                                    print(f'[{now - t0:6.2f}s] PosterBoard CollectionsPoster hit! Soaking 10s before triggering loader_return...', flush=True)
                                elif return_triggered_at is None and now - all_ready_at >= 10.0:
                                    assert kern_pa != 0, 'Missing kern_pa from DEGAS_WINDOW_OK'
                                    loader_return_info = trigger_loader_return(p, events, gdb_sock_path, kern_pa, tmp_chk)
                                    return_triggered_at = time.monotonic()
                                    rec('loader_return_triggered', str(loader_return_info))
                                elif return_triggered_at is not None:
                                    if 'quiesce_telemetry_cpufreq' in milestones and 'quiesce_telemetry_disp' in milestones:
                                        if quiesce_tail_seen_at is None:
                                            quiesce_tail_seen_at = now
                                        elif now - quiesce_tail_seen_at >= 1.0:
                                            done_reason = 'all_run9a_gates_passed'
                                            break
                                    elif now - return_triggered_at >= 20.0:
                                        done_reason = 'loader_return_quiesce_timeout'
                                        break
                            elif now - core_ready_at >= 180.0:
                                done_reason = 'core_passed_posterboard_wait_timeout'
                                break

                time.sleep(0.25 if return_triggered_at is not None else 0.5)

            if p.poll() is None:
                qmp_req(p, 'stop', events)
                if ramoops_pa and ramoops_sz:
                    qmp_req(p, 'pmemsave', events, {'val': ramoops_pa, 'size': ramoops_sz, 'filename': str(ramoops_bin)})
                    sig, start, sz, cap, txt = decode_ramoops_buf(ramoops_bin.read_bytes())
                    ramoops_txt.write_text(txt, encoding='utf-8')
                    print(f'Final ramoops: sig=0x{sig:08x} size={sz}/{cap} ({len(txt.splitlines())} lines)', flush=True)
                for tf in (tmp_ram, tmp_chk, tmp_ppm):
                    if tf.exists():
                        tf.unlink()
                if persist_pa and persist_sz:
                    persist_bin = OUTDIR / 'run10c-qemu-persist.bin'
                    qmp_req(p, 'pmemsave', events, {'val': persist_pa, 'size': persist_sz, 'filename': str(persist_bin)})
                    pb = persist_bin.read_bytes()
                    if len(pb) >= 32:
                        pmag, pver, pseq, pcap, pstart, psize, ptot = struct.unpack_from('<IIIIIIQ', pb, 0)
                        body = pb[32:32+pcap] if pcap <= len(pb) - 32 else b""
                        if psize >= pcap and pstart < pcap:
                            linear = body[pstart:] + body[:pstart]
                        else:
                            linear = body[:min(psize, len(body))]
                        persist_txt = linear.decode('utf-8', errors='replace')
                        (OUTDIR / 'run10c-qemu-persist.txt').write_text(persist_txt, encoding='utf-8')
                        persist_info = {
                            'pa': hex(persist_pa), 'sz': hex(persist_sz),
                            'magic': hex(pmag), 'version': pver, 'boot_seq': pseq,
                            'cap': pcap, 'start': pstart, 'size': psize, 'total_written': ptot,
                            'lines': len(persist_txt.splitlines()),
                        }
                        print(f'[run10c] HKLG persist-log dumped: {persist_info}', flush=True)
                qmp_req(p, 'quit', events)
                p.wait(timeout=15)

            final_txt = ramoops_txt.read_text(errors='replace') if ramoops_txt.is_file() else ''
            final_lines = final_txt.splitlines()

            vibrancy_enabled_line = ''
            for ln in final_lines:
                if 'hakios: SpringBoard: Metal GPU draws, keeping vibrant/Liquid Glass views enabled' in ln:
                    vibrancy_enabled_line = ln.strip()
                    break

            cpufreq_lines = [ln.strip() for ln in final_lines if 'mtk_cpufreq:' in ln]
            cpufreq_safe_on_qemu = (
                ('Gate 1 FAIL' in '\n'.join(cpufreq_lines) and 'kHz (idx=' not in '\n'.join(cpufreq_lines))
                or len(cpufreq_lines) == 0
            )

            live_run8i_libs_ok = (
                bool(re.search(r'-rwxr-xr-x\s+1\s+13336208\s+/hakios/lib/libhakiosair\.dylib', final_txt)) and
                bool(re.search(r'-rwxr-xr-x\s+1\s+385968\s+/hakios/lib/HakiosMetal\.bundle/HakiosMetal', final_txt)) and
                bool(re.search(r'-rw-r--r--\s+1\s+762\s+/hakios/lib/HakiosMetal\.bundle/Info\.plist', final_txt)) and
                bool(re.search(r'-rwxr-xr-x\s+1\s+141344\s+/hakios/lib/libhakios-sb\.dylib', final_txt)) and
                bool(re.search(r'-rwxr-xr-x\s+1\s+69392\s+/hakios/lib/libhakios-mad\.dylib', final_txt)) and
                bool(re.search(r'-rwxr-xr-x\s+1\s+50640\s+/hakios/lib/libhakios-quiesce\.dylib', final_txt)) and
                ('/hakios/lib/libhakios-mad.dylib mobileactivationd' in final_txt) and
                ('/hakios/lib/libhakios-quiesce.dylib bluetoothd safetyalertsd spaceattributiond destinationd navd' in final_txt)
            )

            pac_fault_lines = [
                ln for ln in final_lines
                if re.search(r'(PAC failure|pointer authentication|EXC_BAD_ACCESS.*PAC|BRK #0xc47|autibsp.*fault)', ln, re.I)
            ]

            err_lines = [
                ln for ln in final_lines
                if re.search(r'(Library not loaded|Symbol not found|dyld\[.*\]: .*(error|fail|cannot|could not|missing|abort|fatal|not found|invalid|rejected)|code signature invalid|CS_KILL|amfid.*reject|dlopen.*failed)', ln, re.I)
            ]

            all_unnest_lines = [ln.strip() for ln in final_lines if 'triggered unnest of range' in ln]
            unnest_false_positive_lines = []
            unnest_intentional_text_hooks = []
            for uln in all_unnest_lines:
                mu = re.match(r'^(SpringBoard|backboardd)\[\d+\] triggered unnest of range 0x([0-9a-fA-F]+)->0x([0-9a-fA-F]+)', uln)
                if mu and int(mu.group(2), 16) < 0x1F7C00000 and int(mu.group(3), 16) <= 0x1F7C00000:
                    unnest_intentional_text_hooks.append(uln)
                else:
                    unnest_false_positive_lines.append(uln)
            unnest_spam_eliminated = (
                len(unnest_false_positive_lines) == 0 and
                len(unnest_intentional_text_hooks) <= 3
            )

            host_stats_warn_lines = [ln for ln in final_lines if 'host_statistics64() count is larger than expected' in ln]

            mad_hook_lines = [ln.strip() for ln in final_lines if 'hakios: mad:' in ln]
            mad_safety_crash_lines = [
                ln for ln in final_lines
                if re.search(
                    r'(NSInvalidArgumentException|_getCString:maxLength:encoding:|Terminating app due to uncaught exception|'
                    r'hakios: crash .*(mobileactivationd|safetyalertsd|bluetoothd|spaceattributiond)|'
                    r'(mobileactivationd|safetyalertsd|bluetoothd|spaceattributiond).*uncaught exception)',
                    ln, re.I
                )
            ]

            quiesced_daemon_lines = [
                ln.strip() for ln in final_lines
                if re.search(r'hakios: quiesced (bluetoothd|safetyalertsd|spaceattributiond|destinationd|navd)\[\d+\]', ln)
            ]
            quiesced_counts = {}
            for qln in quiesced_daemon_lines:
                mq = re.search(r'hakios: quiesced (bluetoothd|safetyalertsd|spaceattributiond|destinationd|navd)\[(\d+)\]', qln)
                if mq:
                    dname = mq.group(1)
                    quiesced_counts[dname] = quiesced_counts.get(dname, 0) + 1

            bt_post_main_spam = [
                ln for ln in final_lines
                if ('bluetoothd: No bluetooth on this device' in ln or 'Bluetooth Super Server Robot Destroyer' in ln)
            ]

            quiesce_daemons_clean = (
                len(mad_safety_crash_lines) == 0 and
                any('hakios: mad: ours is in, loaded by "mobileactivationd"' in l for l in mad_hook_lines) and
                any('-[MobileActivationDaemon getActivationStateWithCompletionBlock:] hooked' in l for l in mad_hook_lines) and
                quiesced_counts.get('bluetoothd', 0) == 1 and
                all(cnt == 1 for cnt in quiesced_counts.values()) and
                len(bt_post_main_spam) == 0
            )

            quiesce_cpufreq_1 = [ln.strip() for ln in final_lines if 'mtk-cpufreq: [quiesce 1/2]' in ln]
            quiesce_cpufreq_2 = [
                ln.split('mtk-disp: [quiesce]')[0].strip()
                for ln in final_lines if 'mtk-cpufreq: [quiesce 2/2]' in ln
            ]
            quiesce_disp_lines = [
                ('mtk-disp: [quiesce]' + ln.split('mtk-disp: [quiesce]', 1)[1]).strip()
                for ln in final_lines if 'mtk-disp: [quiesce]' in ln
            ]
            tail_window = '\n'.join(final_lines[-80:]) if final_lines else ''
            quiesce_telemetry_ok = (
                len(quiesce_cpufreq_1) == 1 and
                len(quiesce_cpufreq_2) == 1 and
                len(quiesce_disp_lines) == 1 and
                quiesce_disp_lines[0].startswith('mtk-disp: [quiesce] fb_nc=1 ') and
                'mtk-cpufreq: [quiesce 1/2]' in tail_window and
                'mtk-cpufreq: [quiesce 2/2]' in tail_window and
                'mtk-disp: [quiesce] fb_nc=1 ' in tail_window
            )

            gates = {
                'gate01_8_cores_RRRRRRRR': ('all 8 processors are running (RRRRRRRR)' in final_txt),
                'gate02_zero_panics': ('panic(' not in final_txt.lower() and 'kernel panic' not in final_txt.lower()),
                'gate03_zero_serrors': ('serror' not in final_txt.lower()),
                'gate04_zero_pac_faults': (len(pac_fault_lines) == 0),
                'gate05_toprgu_inert_on_qemu': (
                    'mtk-toprgu: TOPRGU absent/emulated (mode=0xffffffff len=0xffffffff); warm-reset/watchdog disabled' in final_txt and
                    'mtk-toprgu: arming' not in final_txt and
                    'mtk-toprgu: firing' not in final_txt
                ),
                'gate06_mali_mode3_logged': ('mtk-mali: starting Phase 3 Panthor bring-up (mtk_mali=3,' in final_txt),
                'gate07_mali_gate1_abort': bool(re.search(r'mtk-mali: \[Gate 1\] GPUEB absent/not running \(GPR_IPI_MAGIC=0x(00000000|ffffffff)', final_txt)),
                'gate08_mali_zero_gpu_mmio_touch': (
                    'mtk-mali: [Gate 2]' not in final_txt and
                    'mtk-mali: [Gate 4]' not in final_txt and
                    'mtk-mali: [Phase 3]' not in final_txt and
                    'mtk-mali-p2:' not in final_txt and
                    'HakiosPanthor: published' not in final_txt
                ),
                'gate09_metal_not_published_sw_fallback': (
                    'IOAcceleratorES: degas-mt6897 mtk_mali=3 metal=1: deferring MetalPluginName publication until HakiosPanthor ready (safe software fallback active)' in final_txt and
                    'IOAcceleratorES: published MetalPluginName=' not in final_txt and
                    'IOAcceleratorES: applied queued MetalPluginName=' not in final_txt and
                    'ArcturusEngine: metal=' not in final_txt
                ),
                'gate10_cpufreq_safe_on_qemu': cpufreq_safe_on_qemu,
                'gate11_apfs_run8i_userland_and_inject_conf': gate3_apfs_ok,
                'gate12_live_audio_plist_0644': bool(re.search(r'-rw-r--r--\s+1\s+\d+\s+/hakios/lib/HakiosAudio\.driver/Info\.plist', final_txt)),
                'gate13_live_run8i_libs_and_inject_verified': live_run8i_libs_ok,
                'gate14_audio_hal_loaded': ('hakios: audio: the speaker is with the HAL (/dev/hakios-audio: open)' in final_txt),
                'gate15_zero_eacces_audio': ('HakiosAudio' not in '\n'.join(l for l in final_lines if 'EACCES' in l or 'Permission denied' in l)),
                'gate16_arcturus_hud_suppressed': ('hakios: arcturus-hud: initialized in SpringBoard' not in final_txt and 'hakios: arcturus-hud:' not in final_txt),
                'gate17_fips_pass': ('all tests PASSED' in final_txt),
                'gate18_swap_1': ('MiniIOMobileFramebuffer: swap 1' in final_txt),
                'gate19_backboardd_input_non_null': bool(re.search(r'hakios: input: touch screen service 0x[1-9a-fA-F][0-9a-fA-F]*, buttons 0x[1-9a-fA-F][0-9a-fA-F]*', final_txt)),
                'gate20_springboard_alive': ('hakios: SpringBoard:' in final_txt),
                'gate21_springboard_vibrancy_enabled': (
                    'hakios: SpringBoard: Metal GPU draws, keeping vibrant/Liquid Glass views enabled' in final_txt and
                    'no GPU draws, vibrant views are plain' not in final_txt
                ),
                'gate22_posterboard_collections': (
                    'hakios: PosterBoard: a hero poster asked of Mercury becomes the collections poster' in final_txt and
                    'hakios: PosterBoard: Metal is here: the hero poster left as iOS 27 has it' not in final_txt
                ),
                'gate23_mtk_ufs_ro_21_of_21_and_sha256': ('mtk-ufs: whitelist selftest PASS (21/21 checks)' in final_txt and mtk_ufs_sha_ok),
                'gate24_flat_and_bootb_budget': gate8_budget_ok,
                'gate25_bootb_unpack_chain_verified': gate8_unpack_ok,
                'gate26_zero_dyld_cs_errors': (len(err_lines) == 0),
                'gate27_zero_unnest_false_positive_spam': unnest_spam_eliminated,
                'gate28_zero_host_statistics64_warnings': (len(host_stats_warn_lines) == 0),
                'gate29_zero_mad_safetyalertsd_crashes_and_quiesce_clean': quiesce_daemons_clean,
                'gate30_loader_return_quiesce_telemetry': quiesce_telemetry_ok,
                'gate31_run9a_soft_backlight_active': ('backlight: board degas-mt6897, backend soft, level 600' in final_txt),
                'gate32_run9a_kva_buffer_headroom_3600mb': bool(re.search(r'memory: addresses for buffers: \d+ and \d+ of [34]\d\d\d MB each', final_txt)),
                'gate33_run10b_uefi_gpt_super_fwpack_collected': (
                    'DEGAS_GPT_SCAN parts=97 slot=_b' in serial_log.read_text(errors='replace') and
                    'DEGAS_FWPACK_OK files=4' in serial_log.read_text(errors='replace')
                ),
                'gate34_run10b_xnu_fwpack_mapped_and_logged': (
                    'firmware-pack: FWPK ready (4 files,' in final_txt and
                    'mali_csffw.bin (65536 B)' in final_txt and
                    'focaltech_ts_fw_degas.bin (40010 B)' in final_txt
                ),
                'gate35_mtk_wifi_p1_start_and_fwpack_mac': (
                    'mtk-wifi: starting MT6897 Connsys Phase 1 probe (mtk_wifi=1, target=soc7_0/MT6637)' in final_txt and
                    'mtk-wifi: [Gate 0] fwpack found wifi.cfg (16 B)' in final_txt and
                    'mtk-wifi: [Gate 0] fwpack=1/7 mac=' in final_txt
                ),
                'gate36_mtk_wifi_p1_qemu_safe_abort_zero_writes': (
                    'mtk-wifi: [Gate 1] SPM CONN absent/emulated' in final_txt and
                    'mtk-wifi: [quiesce] mode=1 code=2 stage=1' in final_txt and
                    'mtk-wifi: [Gate 2]' not in final_txt and
                    'mtk-wifi: [Gate 3]' not in final_txt and
                    'mtk-wifi: [Gate 4]' not in final_txt
                ),
                'gate37_run10b_fb_dirty_active_and_dvfsrc_qemu_safe': (
                    len(quiesce_disp_lines) == 1 and
                    bool(re.search(r'dirty_skip=[1-9]\d*%', quiesce_disp_lines[0])) and
                    'dvfsrc=' not in quiesce_disp_lines[0]
                ),
                'gate38_run10c_persist_log_hklg_mirror': (
                    persist_pa != 0 and persist_sz >= 0x40000 and
                    persist_info.get('magic') == '0x474c4b48' and
                    persist_info.get('version') == 1 and
                    persist_info.get('boot_seq') == 1 and
                    persist_info.get('size', 0) > 10000 and
                    'ramoops: persist-log active' in final_txt and
                    'ramoops: persist-log active' in persist_txt and
                    '=== 38 checks, 0 failed ===' in persist_txt
                ),
            }
            assert len(gates) == 38, f'Expected 38 gates, got {len(gates)}'

            checks_38_ok = ('=== 38 checks, 0 failed ===' in final_txt)

            summary = {
                'done_reason': done_reason,
                'all_gates_pass': all(gates.values()),
                'gates_passed': sum(1 for v in gates.values() if v),
                'gates_total': len(gates),
                'checks_38_pass': checks_38_ok,
                'mtk_ufs_sha256': mtk_ufs_sha,
                'springboard_vibrancy_line': vibrancy_enabled_line,
                'cpufreq_lines': cpufreq_lines,
                'quiesced_daemon_lines': quiesced_daemon_lines,
                'quiesced_daemon_counts': quiesced_counts,
                'bt_post_main_spam_count': len(bt_post_main_spam),
                'quiesce_telemetry_lines': quiesce_cpufreq_1 + quiesce_cpufreq_2 + quiesce_disp_lines,
                'unnest_false_positive_spam_count': len(unnest_false_positive_lines),
                'unnest_intentional_text_hook_lines': unnest_intentional_text_hooks,
                'mad_hook_lines': mad_hook_lines,
                'host_statistics64_warning_count': len(host_stats_warn_lines),
                'mad_safetyalertsd_crash_lines': mad_safety_crash_lines,
                'pac_fault_lines': pac_fault_lines,
                'dyld_cs_errors': err_lines,
                'loader_return_info': loader_return_info,
                'elapsed_s': round(time.monotonic() - t0, 2),
                'ramoops_pa': hex(ramoops_pa),
                'ramoops_sz': hex(ramoops_sz),
                'ramoops_lines': len(final_lines),
                'persist_log_info': persist_info,
                'serial_lines': len(serial_log.read_text(errors='replace').splitlines()) if serial_log.is_file() else 0,
                'bootlogo_stats': bootlogo_stats,
                'applelogo_stats': applelogo_stats,
                'gate3_apfs_details': gate3_apfs_details,
                'gate8_details': gate8_details,
                'gates': gates,
                'milestones': milestones,
            }
            (OUTDIR / 'run10c-qemu-summary.json').write_text(json.dumps(summary, indent=2) + '\n', encoding='utf-8')
            print(json.dumps(summary, indent=2), flush=True)
            assert summary['all_gates_pass'], 'One or more Run 10C QEMU gates FAILED!'
            assert checks_38_ok, '38 checks did not pass!'
            assert len(err_lines) == 0, f'dyld/CS errors detected: {err_lines}'
        finally:
            if con_sock is not None:
                try:
                    con_sock.close()
                except OSError:
                    pass
            if p.poll() is None:
                p.kill()
                p.wait()
            for spath in (sock_path, gdb_sock_path):
                if spath.exists():
                    spath.unlink()


if __name__ == '__main__':
    main()
