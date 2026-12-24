#!/usr/bin/env python3
"""orca_probe.py - Orca echo のMCU系統を調べる読み取り専用ツール

  python orca_probe.py list             HIDインターフェースを列挙（キーボードには何も送らない）
  python orca_probe.py query            機種名やバージョンを問い合わせる（RTL系の更新チャネルがある時だけ）
  python orca_probe.py firmware         Launcherの公開APIから純正ファームの一覧を取り、JSONに保存
  python orca_probe.py fetch            純正ファームを stock/ に保存して解析
  python orca_probe.py trackball        自作版トラックボールの状態を表示（自作ファーム専用）
  python orca_probe.py touch            自作版トラックパッドの状態を表示（自作ファーム専用）
  python orca_probe.py link             自作版と左手の通信の状態を表示（自作ファーム専用）
  python orca_probe.py analyze FILE     手元の純正ファームを解析してMCU系統を推定

list / query には `pip install hidapi` が必要。USBケーブルで有線モードにして実行する。
書き込み系の命令(0x62-0x66)は実装していない。
"""
import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import time
import urllib.request

VID = 0x3434
DFU_PAGE = 0x008C      # Keychron/zmk rtl8762g の更新用インターフェース
VIA_PAGE = 0xFF60      # Launcher / VIA のRaw HID
REPORT_LEN = 32
READ_ONLY = {0x60: "model", 0x61: "dfu", 0x6E: "patch", 0x6F: "build"}


def load_hid():
    try:
        import hid
        hid.device
        return hid
    except (ImportError, AttributeError):
        sys.exit("hidapi がありません。`pip install hidapi` を実行してください"
                 "（同名の `hid` パッケージが入っていれば先に削除）。")


def enumerate_devices(pid=None):
    return [d for d in load_hid().enumerate(VID, 0)
            if pid is None or d["product_id"] == pid]


def frame(op, sn):
    if op not in READ_ONLY:
        raise ValueError("読み取り専用ではない命令です: 0x%02x" % op)
    body = bytes([op])
    n = len(body) + 2
    return bytes([0xAA, 0x55, n, ~n & 0xFF, sn]) + body + struct.pack("<H", sum(body))


def parse(buf):
    """(ack_sn, op, status, payload) を返す。未完成や不正なら None。"""
    if len(buf) < 5 or buf[0] != 0xAA or buf[1] not in (0x55, 0x56):
        return None
    n = buf[2]
    if n < 6 or buf[3] != ~n & 0xFF or len(buf) < 5 + n:
        return None
    body = buf[5:3 + n]
    if struct.unpack("<H", buf[3 + n:5 + n])[0] != sum(body) & 0xFFFF:
        return None
    return body[1], body[2], body[3], bytes(body[4:])


def ask(dev, op, sn, timeout=2.0):
    dev.write(b"\xB2" + frame(op, sn).ljust(REPORT_LEN, b"\0"))
    end, buf = time.monotonic() + timeout, b""
    while time.monotonic() < end:
        r = bytes(dev.read(REPORT_LEN + 33, 200))
        if not r or r[0] != 0xB1:
            continue
        chunk = r[1:]
        buf = buf + chunk if buf else (chunk if chunk[:1] == b"\xAA" else b"")
        got = parse(buf)
        if got:
            if got[0] == sn and got[1] == op:
                return got
            buf = b""
        elif len(buf) > 256:
            buf = b""
    return None


def text(b):
    return b.split(b"\0", 1)[0].decode("ascii", "replace")


def cmd_list(args):
    devs = enumerate_devices(args.pid)
    if not devs:
        sys.exit("Keychron (VID 3434) が見つかりません。USB接続と有線モードを確認してください。")
    for pid in sorted({d["product_id"] for d in devs}):
        mine = [d for d in devs if d["product_id"] == pid]
        print("\n%04x:%04x  %s  release=%04x  vpId=%d" % (
            VID, pid, mine[0].get("product_string") or "?",
            mine[0].get("release_number") or 0, VID * 65536 + pid))
        for d in sorted(mine, key=lambda d: (d["interface_number"], d["usage_page"])):
            tag = {DFU_PAGE: "<- RTL系の更新チャネル", VIA_PAGE: "<- Launcher/VIA"}.get(d["usage_page"], "")
            print("   if=%s usage_page=%04x usage=%04x %s" % (
                d["interface_number"], d["usage_page"], d["usage"], tag))
        if any(d["usage_page"] == DFU_PAGE for d in mine):
            print("   => RTL8762G系の可能性が高い。次は query --pid 0x%04x" % pid)
        elif any(d["usage_page"] == VIA_PAGE for d in mine):
            print("   => 0x8Cなし。nRF52840系か未知の構成。次は firmware --pid 0x%04x" % pid)


def cmd_query(args):
    devs = [d for d in enumerate_devices(args.pid) if d["usage_page"] == DFU_PAGE]
    if not devs:
        sys.exit("更新チャネル(0x8C)がありません。何も送信していません。")
    if len({d["product_id"] for d in devs}) > 1:
        sys.exit("Keychron機が複数あります。--pid でOrca echoを指定してください。")
    dev = load_hid().device()
    dev.open_path(devs[0]["path"])
    try:
        for sn, op in enumerate(READ_ONLY, 1):
            got = ask(dev, op, sn)
            if not got:
                print("%-6s 応答なし" % READ_ONLY[op])
                continue
            p = got[3]
            if op == 0x60 and len(p) >= 34:
                print("model  %s  fw=%s  hw=%s  chip_id=%s" % (
                    text(p[:10]), text(p[12:22]), text(p[22:32]), p[37] if len(p) > 37 else "?"))
            elif op == 0x6F:
                print("build  %s" % text(p))
            else:
                print("%-6s %s" % (READ_ONLY[op], p.hex(" ")))
    finally:
        dev.close()


def cmd_firmware(args):
    if args.pid is None:
        sys.exit("--pid を指定してください（list で確認できます）。")
    vp = VID * 65536 + args.pid
    for kind in ("product", "firmware"):
        url = "https://launcher.keychron.com/vapi/v2/%s/%d" % (kind, vp)
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "orca-probe"})
            with urllib.request.urlopen(req, timeout=20) as r:
                data = json.load(r)
        except Exception as e:
            print("%s: 取得失敗 (%s)" % (url, e))
            continue
        name = "orca_%s.json" % kind
        with open(name, "w", encoding="utf-8") as f:
            json.dump(data, f, ensure_ascii=False, indent=2)
        print("%s を保存しました" % name)
        blob = json.dumps(data, ensure_ascii=False)
        for path in sorted(set(re.findall(r'"([^"]+\.(?:bin|uf2|hex|zip))[^"]*"', blob))):
            print("   " + path)


def analyze(data):
    out = {"size": len(data), "format": "不明", "family": "不明", "strings": []}
    if data[:4] == b"UF2\n" and len(data) >= 32:
        fam = struct.unpack("<I", data[28:32])[0]
        out["format"] = "UF2 family=0x%08x" % fam
        if fam == 0xADA52840:
            out["family"] = "nRF52840"
        blocks = (data[i:i + 512] for i in range(0, len(data), 512))
        data = b"".join(b[32:32 + struct.unpack("<I", b[16:20])[0]] for b in blocks if len(b) == 512)
    elif data[:4] == struct.pack("<I", 0x96F3B83D):
        out["format"] = "MCUboot image"
    elif re.fullmatch(rb"KC[A-Z0-9]{6}", data[0x208:0x210]):
        out["format"] = "Realtek OTA model=%s" % data[0x208:0x210].decode()
        out["family"] = "RTL8762G"
    words = rb"rtl87|realtek|nrf5|nordic|3222|paw|pmw|pixart|split|peripheral|trackball|touch|scroll|kscan|595|orca"
    seen = []
    for s in re.findall(rb"[\x20-\x7e]{5,}", data):
        if re.search(words, s, re.I) and s not in seen:
            seen.append(s)
    out["strings"] = [s.decode()[:100] for s in seen[:60]]
    return out


# API は相対パスしか返さないため、Keychron公式ホストの候補を順に試す
BASES = ("https://launcher.keychron.com/", "https://launcher.keychron.com/vapi/",
         "https://launcher.keychron.com/vapi/v2/", "https://launcher.keychron.com/api/",
         "https://sysmgr.keychron.cn/", "https://sysmgr.keychron.cn/api/")


def curl(url):
    r = subprocess.run(["curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https",
                        "--max-time", "60", url], capture_output=True)
    return r.stdout if r.returncode == 0 else None


def is_text(data):
    head = data[:512].lstrip().lower()
    return len(data) < 4096 or head.startswith((b"<", b"{", b"["))


def cmd_fetch(args):
    pid = 0x048D if args.pid is None else args.pid
    raw = curl("https://launcher.keychron.com/vapi/v2/firmware/%d" % (VID * 65536 + pid))
    if not raw:
        sys.exit("ファーム一覧を取得できませんでした。")
    paths = sorted(set(re.findall(r"upload/device/[0-9]+/bin/[0-9a-f-]+\.bin",
                                  raw.decode("utf-8", "replace").replace("\\/", "/"))))
    if not paths:
        sys.exit("一覧にファームのパスがありません。")
    os.makedirs("stock", exist_ok=True)
    with open("stock/firmware.json", "wb") as f:
        f.write(raw)
    missing = 0
    for path in paths:
        for base in BASES:
            data = curl(base + path)
            if data and not is_text(data):
                out = os.path.join("stock", os.path.basename(path))
                with open(out, "wb") as f:
                    f.write(data)
                print("\n保存: %s\n取得元 %s\nSHA256 %s" % (out, base + path, hashlib.sha256(data).hexdigest()))
                show(analyze(data))
                break
        else:
            missing += 1
            print("\n取得できず: " + path)
    if missing:
        sys.exit(1)


def show(r):
    print("サイズ %d bytes\n形式   %s\n系統   %s\n手がかり文字列:" % (r["size"], r["format"], r["family"]))
    print("\n".join("   " + s for s in r["strings"]) or "   なし")


def cmd_analyze(args):
    with open(args.file, "rb") as f:
        show(analyze(f.read()))


def open_test_firmware(args):
    pid = 0x048D if args.pid is None else args.pid
    devs = [d for d in enumerate_devices(pid) if d["usage_page"] == VIA_PAGE]
    if len(devs) != 1:
        sys.exit("Orca echo の診断用インターフェースが見つかりません。")
    if "test" not in (devs[0].get("product_string") or ""):
        sys.exit("純正ファームのようです。何も送信していません。")
    dev = load_hid().device()
    dev.open_path(devs[0]["path"])
    return dev


def poll_diagnostics(args, command, prompt, show):
    dev = open_test_firmware(args)
    print(prompt)
    try:
        for _ in range(10):
            dev.write(b"\0" + bytes([command]).ljust(32, b"\0"))
            r = bytes(dev.read(64, 500))
            if len(r) < 26 or r[0] != command:
                print("応答なし（このファームには診断機能がありません）")
                return
            if r[1] != 1:
                sys.exit("診断データの形式が違います（%d）" % r[1])
            print(show(r))
            time.sleep(1)
    finally:
        dev.close()


SENSOR_STATES = {0: "起動中", 1: "センサーが応答しない", 2: "動作中", 3: "ピン設定エラー"}


def cmd_trackball(args):
    def show(r):
        dx, dy, samples, errors = struct.unpack("<hhII", r[9:21])
        return "%s ID=%02x/%02x CPI=%d/%d motion=%02x pin=%d 直近=(%d,%d) 検出=%d 送信失敗=%d" % (
            SENSOR_STATES.get(r[2], r[2]), r[3], r[4], r[5], r[6], r[7], r[8], dx, dy, samples, errors)

    poll_diagnostics(args, 0xD0, "10秒間、ボールを転がしてください。", show)


def cmd_touch(args):
    def show(r):
        pos, low, high, touches, taps = struct.unpack("<5H", r[4:14])
        notches, reads, errors = struct.unpack("<iII", r[14:26])
        span = "%d-%d" % (low, high) if low <= high else "なし"
        return "%s 線(INT/SDA/SCL)=%d%d%d 位置=%d 範囲=%s 接触=%d タップ=%d 段数=%d 読取=%d 失敗=%d" % (
            SENSOR_STATES.get(r[2], r[2]), r[3] & 1, r[3] >> 1 & 1, r[3] >> 2 & 1,
            pos, span, touches, taps, notches, reads, errors)

    poll_diagnostics(args, 0xD1, "10秒間、パッドを端から端までなぞってください。", show)


def cmd_link(args):
    dev = open_test_firmware(args)

    def ask(command):
        dev.write(b"\0" + bytes([command]).ljust(32, b"\0"))
        r = bytes(dev.read(64, 500))
        if len(r) < 32 or r[0] != command:
            sys.exit("応答なし（このファームには通信の診断機能がありません）")
        if r[1] != 1:
            sys.exit("診断データの形式が違います（%d）" % r[1])
        return r

    print("10秒間、左手のキーをいくつか押したままにしたり、パッドをなぞったり、ホイールを回したりしてください。")
    try:
        for _ in range(10):
            r = ask(0xD2)
            frames, bad, timeouts, acks = struct.unpack("<IIHH", r[4:16])
            held = [n for n in range(128) if r[16 + n // 8] >> (n % 8) & 1]
            print("左手=%s 受信=%d 不正=%d 応答あり=%d 応答なし=%d 最後の命令=%02x 押下位置=%s" % (
                "接続" if r[2] & 1 else "未接続", frames, bad, acks, timeouts, r[3], held or "なし"))
            time.sleep(1)
        r = ask(0xD3)
        seen = ["%02X" % (0xA0 + n) for n in range(48) if r[2 + n // 8] >> (n % 8) & 1]
        print("届いた命令: %s" % (" ".join(seen) or "なし"))
        print("センサー: %d回 最後の中身=%s" % (
            struct.unpack("<H", r[8:10])[0], r[11:11 + min(r[10], 12)].hex() or "なし"))
        print("番号別の回数（1=左パッド、ほか=ホイール）: %s" % list(r[23:27]))
    finally:
        dev.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    for name, fn in (("list", cmd_list), ("query", cmd_query), ("firmware", cmd_firmware), ("fetch", cmd_fetch),
                     ("trackball", cmd_trackball), ("touch", cmd_touch), ("link", cmd_link)):
        s = sub.add_parser(name)
        s.add_argument("--pid", type=lambda v: int(v, 16), help="USB PID（16進）")
        s.set_defaults(fn=fn)
    s = sub.add_parser("analyze")
    s.add_argument("file")
    s.set_defaults(fn=cmd_analyze)
    args = p.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
