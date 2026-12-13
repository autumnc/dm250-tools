#!/usr/bin/env python3
import sys, os, struct, subprocess, hashlib

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = "/home/ywz/initramfs-p4.cpio"
NEWINIT = os.path.join(HERE, "init")
OUT = "/home/ywz/p4.initramfs.new.img"

def parse(buf):
    entries = []
    off = 0
    while True:
        hdr = buf[off:off+110]
        if hdr[:6] != b"070701":
            raise SystemExit("bad newc magic at %d: %r" % (off, hdr[:6]))
        fields = [int(hdr[6+i*8:6+(i+1)*8], 16) for i in range(13)]
        ino, mode, uid, gid, nlink, mtime, size, dmaj, dmin, rmaj, rmin, namesize, check = fields
        name_start = off + 110
        name = buf[name_start:name_start+namesize-1]
        p1 = (4 - ((110 + namesize) % 4)) % 4
        data_start = name_start + namesize + p1
        data = buf[data_start:data_start+size]
        p2 = (4 - (size % 4)) % 4
        end = data_start + size + p2
        raw = buf[off:end]
        entries.append(dict(off=off, end=end, hdr=hdr, fields=fields, name=name,
                            data=data, raw=raw, size=size, namesize=namesize))
        if name == b"TRAILER!!!":
            break
        off = end
    return entries, off

def main():
    buf = open(SRC, "rb").read()
    entries, end = parse(buf)
    print("entries:", len(entries), "parsed bytes:", end, "of", len(buf))
    target = None
    for e in entries:
        if e["name"] in (b"init", b"/init", b"./init"):
            target = e
            break
    if target is None:
        names = [e["name"] for e in entries if b"init" in e["name"]]
        raise SystemExit("no init entry; candidates=%r" % names)
    newdata = open(NEWINIT, "rb").read()
    print("replacing %r size %d -> %d" % (target["name"], target["size"], len(newdata)))

    out = bytearray()
    for e in entries:
        if e is not target:
            out += e["raw"]
            continue
        hdr = bytearray(e["hdr"])
        # c_filesize field is bytes 54..62 (magic 6 + 6*8)
        hdr[54:62] = ("%08x" % len(newdata)).encode()
        namesize = e["namesize"]
        namebytes = e["hdr"][:]  # not used
        name_part = buf[e["off"]+110 : e["off"]+110+namesize]
        p1 = (4 - ((110 + namesize) % 4)) % 4
        p2 = (4 - (len(newdata) % 4)) % 4
        out += bytes(hdr) + name_part + b"\x00"*p1 + newdata + b"\x00"*p2

    open("/home/ywz/initramfs-p4-new.cpio", "wb").write(out)
    print("new cpio bytes:", len(out))

    # gzip -9 -n then KRNL wrapper
    gz = subprocess.run(["gzip", "-9", "-n", "-c"], input=bytes(out),
                        stdout=subprocess.PIPE, check=True).stdout
    img = b"KRNL" + struct.pack("<I", len(gz)) + gz
    open(OUT, "wb").write(img)
    print("gzip len:", len(gz), "img len:", len(img))
    print("img md5:", hashlib.md5(img).hexdigest())

    # ---- verify ----
    b = open(OUT, "rb").read()
    assert b[:4] == b"KRNL"
    gzlen = struct.unpack("<I", b[4:8])[0]
    assert gzlen == len(gz)
    dec = subprocess.run(["gzip", "-dc"], input=b[8:8+gzlen],
                         stdout=subprocess.PIPE, check=True).stdout
    assert dec == bytes(out), "roundtrip mismatch"
    e2, _ = parse(dec)
    # every entry except init byte-identical to original
    oldmap = {e["name"]: e for e in entries}
    for e in e2:
        if e["name"] in (b"init", b"/init", b"./init"):
            continue
        o = oldmap.get(e["name"])
        assert o is not None, "extra entry %r" % e["name"]
        assert o["raw"] == e["raw"], "entry changed: %r" % e["name"]
    assert len(e2) == len(entries), "entry count changed"
    newinit_back = [e for e in e2 if e["name"] in (b"init", b"/init", b"./init")][0]["data"]
    assert newinit_back == newdata, "init content mismatch"
    print("verify OK: entries unchanged, init replaced, %d bytes" % len(newdata))

if __name__ == "__main__":
    main()
