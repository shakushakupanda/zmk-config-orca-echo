#!/usr/bin/env python3
"""orca_flash.py - Orca echo（右手・U1）用 USBファーム書き込みツール

  orca_flash.py check FILE        ファイルだけを検査（キーボード不要）
  orca_flash.py dryrun FILE       一時領域へ転送して検証まで。動作中のファームは変えない
  orca_flash.py install FILE      転送・検証のあと、本当に入れ替える

右手をUSBでつなぎ、有線モードで使う。`pip install hidapi` が必要。
プロトコルは Keychron/zmk の app/src/dfu/tdfu.c（MIT）と
fossephate/zmk-keychron-b11-pro の解析メモ（MIT）に基づく。
"""
import hashlib
import os
import struct
import sys
import time
import zlib

VID, PID, PAGE = 0x3434, 0x048D, 0x008C
MODEL = b"KCZKORCB"
LOAD_ADDR = 0x0402D000
MAX_SIZE = 0x59000
STOCK_SHA256 = {
    "e3a05925a89634530dc5c3126243dad58902aa58213c8c839f615439642be359": "純正 1.0.1",
    "5dfbaf4b1948102d2800bc300ba30eb23ba122ecf78ee3b66b81f197d8ce1200": "純正 1.0.0",
}
CHUNK = 16


class Error(Exception):
    pass


def check_image(img):
    """このキーボード用の壊れていないイメージか確かめ、表示名を返す。"""
    if not 0x600 < len(img) <= MAX_SIZE:
        raise Error("サイズが範囲外です: %d bytes" % len(img))
    if img[0x208:0x210] != MODEL:
        raise Error("機種名が違います: %r" % img[0x208:0x210])
    if struct.unpack_from("<I", img, 0x1C8)[0] != LOAD_ADDR:
        raise Error("読み込みアドレスが違います")
    if struct.unpack_from("<I", img, 0x1A8)[0] != len(img) - 0x500:
        raise Error("ヘッダのサイズとファイルのサイズが合いません（途中で切れている可能性）")
    if hashlib.sha256(img[0x1A0:]).digest() != img[0x180:0x1A0]:
        raise Error("内蔵のSHA-256が合いません（ファイルが壊れています）")
    return STOCK_SHA256.get(hashlib.sha256(img).hexdigest(), "自作（純正ではない）")


def crc_raw(data):
    return zlib.crc32(data) ^ 0xFFFFFFFF


def frame(op, params, sn, ack):
    body = bytes([op]) + params
    n = len(body) + 2
    f = bytes([0xAA, 0x56 if ack else 0x55, n, ~n & 0xFF, sn]) + body
    return (f + struct.pack("<H", sum(body) & 0xFFFF)).ljust(32, b"\0")


def parse(buf):
    if len(buf) < 5 or buf[0] != 0xAA or buf[1] not in (0x55, 0x56):
        return None
    n = buf[2]
    if n < 6 or buf[3] != ~n & 0xFF or len(buf) < 5 + n:
        return None
    body = buf[5:3 + n]
    if struct.unpack("<H", buf[3 + n:5 + n])[0] != sum(body) & 0xFFFF:
        return None
    return {"sn": body[1], "op": body[2], "status": body[3], "data": bytes(body[4:])}


class Link:
    def __init__(self, dev):
        self.dev, self.sn = dev, 0

    def next_sn(self):
        self.sn = self.sn % 255 + 1
        return self.sn

    def write(self, report):
        if self.dev.write(b"\xB2" + report) < 0:
            raise Error("USBへの書き込みに失敗しました")

    def cmd(self, op, params=b"", ack=False, timeout=2.0, tries=1):
        sn = self.next_sn()
        for _ in range(tries):
            while self.dev.read(65, 1):
                pass
            self.write(frame(op, params, sn, ack))
            end, buf = time.monotonic() + timeout, b""
            while time.monotonic() < end:
                r = bytes(self.dev.read(65, 50))
                if not r or r[0] != 0xB1:
                    continue
                part = r[1:]
                buf = buf + part if buf else (part if part[:1] == b"\xAA" else b"")
                got = parse(buf)
                if got:
                    if got["sn"] == sn and got["op"] == op:
                        return got
                    buf = b""
                elif len(buf) > 256:
                    buf = b""
        raise Error("応答がありません（命令 0x%02x）" % op)


def read_model(link):
    d = link.cmd(0x60, tries=3)["data"]
    text = lambda b: b.split(b"\0", 1)[0].decode("ascii", "replace")
    return text(d[:10]), text(d[12:22])


def transfer(link, img, progress):
    """一時領域への転送と検証。失敗しても動作中のファームは変わらない。"""
    model, version = read_model(link)
    if model.encode() != MODEL:
        raise Error("接続中の機種が違います: %s" % model)
    print("接続中: %s  今のファーム: %s" % (model, version))
    if link.cmd(0x62, b"\0")["status"] != 0:
        raise Error("転送方式を設定できません")
    if link.cmd(0x63, b"\0", ack=True, timeout=5)["status"] != 0:
        raise Error("更新を開始できません")
    z = 0
    for off in range(0, len(img), CHUNK):
        part = img[off:off + CHUNK]
        r = link.cmd(0x64, part, ack=True, timeout=1.0, tries=5)
        z = zlib.crc32(part, z)
        if r["status"] != 0:
            raise Error("転送を拒否されました（位置 0x%x）" % off)
        if len(r["data"]) < 5 or struct.unpack_from("<I", r["data"], 1)[0] != z ^ 0xFFFFFFFF:
            raise Error("転送中にデータが化けました（位置 0x%x）" % off)
        progress(off + len(part), len(img))
    crc = struct.pack("<I", crc_raw(img))
    r = link.cmd(0x65, crc + crc, timeout=30)
    if r["status"] != 0 or r["data"][:1] != b"\0":
        raise Error("キーボード側の検証に失敗しました（コード %s）" % r["data"][:1].hex())


def show_progress(done, total):
    if done == total or done % 8192 < CHUNK:
        print("\r転送 %3d%%" % (done * 100 // total), end="\n" if done == total else "", flush=True)


def open_device():
    try:
        import hid
        hid.device
    except (ImportError, AttributeError):
        raise Error("hidapi がありません。`pip install hidapi` を実行してください")
    found = [d for d in hid.enumerate(VID, PID) if d["usage_page"] == PAGE]
    if len(found) != 1:
        raise Error("Orca echo が%s。有線モードで右手だけをつないでください"
                    % ("複数あります" if found else "見つかりません"))
    dev = hid.device()
    dev.open_path(found[0]["path"])
    return dev


def main(argv):
    if len(argv) != 2 or argv[0] not in ("check", "dryrun", "install"):
        print(__doc__)
        return 2
    action, path = argv
    with open(path, "rb") as f:
        img = f.read()
    kind = check_image(img)
    print("ファイル: %s\n種類: %s\nSHA256: %s" % (os.path.basename(path), kind, hashlib.sha256(img).hexdigest()))
    if action == "check":
        return 0
    if action == "install":
        print("\nこれから U1 のファームを「%s」に入れ替えます。" % kind)
        print("終わるまでUSBを抜かないでください。")
        if input("続けるなら INSTALL と入力: ").strip() != "INSTALL":
            print("中止しました。何も変更していません。")
            return 1
    dev = open_device()
    try:
        link = Link(dev)
        transfer(link, img, show_progress)
        print("検証OK")
        if action == "dryrun":
            print("ここで終了。ファームは入れ替えていません。USBを挿し直すと通常に戻ります。")
            return 0
        link.write(frame(0x66, b"", link.next_sn(), False))
        print("入れ替えを開始しました。1分ほど、USBを抜かずに待ってください。")
        return 0
    finally:
        dev.close()


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (Error, OSError) as e:
        sys.exit("\nエラー: %s" % e)
