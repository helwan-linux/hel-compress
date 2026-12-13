#!/usr/bin/env python3
"""Independent reference reader for the .hc format, written from docs/FORMAT.md only
(it shares no code with the C implementation).

    hc_reference.py list    ARCHIVE [-p PASSWORD]
    hc_reference.py extract ARCHIVE DEST [-p PASSWORD]

Needs: python3, and `zstandard` (zstd blocks), `pynacl` (encrypted archives).
Written as a conformance check, not a hardened extractor: it refuses unsafe paths
but it is not a substitute for the C reader's O_NOFOLLOW handling."""
import bz2, lzma, os, struct, sys, zlib

MAGIC = b"\x89HELC\r\n\x1a"


def die(msg):
    sys.exit("hc_reference: " + msg)


def read_frames(data, hdr):
    """Yield frame bodies (decrypted if needed), verifying integrity."""
    version, flags, chunk, ops, mem_kib = struct.unpack_from("<HHIII", data, 8)
    salt, sheader = data[24:40], data[40:64]
    if data[:8] != MAGIC or version != 1 or flags & ~1:
        die("not a version 1 .hc archive")
    if zlib.crc32(data[:64]) != struct.unpack_from("<I", data, 64)[0]:
        die("header CRC mismatch")
    pos = 68
    enc = bool(flags & 1)
    if enc:
        try:
            import nacl.bindings as nb
        except ImportError:
            die("pynacl is needed for encrypted archives")
        if not hdr["password"]:
            die("password required")
        key = nb.crypto_pwhash_alg(32, hdr["password"].encode(), salt, ops, mem_kib * 1024,
                                   nb.crypto_pwhash_ALG_ARGON2ID13)
        state = nb.crypto_secretstream_xchacha20poly1305_state()
        nb.crypto_secretstream_xchacha20poly1305_init_pull(state, sheader, key)
    first = True
    while pos < len(data):
        (n,) = struct.unpack_from("<I", data, pos)
        pos += 4
        if enc:
            ct = data[pos:pos + n]
            pos += n
            try:
                body, tag = nb.crypto_secretstream_xchacha20poly1305_pull(
                    state, ct, data[:68] if first else None)
            except Exception:
                die("wrong password" if first else "corrupt (authentication failed)")
            first = False
            yield body
            if tag == nb.crypto_secretstream_xchacha20poly1305_TAG_FINAL:
                if pos != len(data):
                    die("trailing bytes after the final frame")
                return
        else:
            body = data[pos:pos + n]
            pos += n
            (crc,) = struct.unpack_from("<I", data, pos)
            pos += 4
            if zlib.crc32(body) != crc:
                die("frame CRC mismatch")
            yield body
            if body[0] == 3:
                if pos != len(data):
                    die("trailing bytes after END")
                return
    die("truncated: no END frame")


def decompress(method, payload, raw_len):
    if method == 0:
        return payload
    if method == 1:
        import zstandard
        return zstandard.ZstdDecompressor().decompress(payload, max_output_size=raw_len)
    if method == 2:
        return zlib.decompress(payload)
    if method == 3:
        return bz2.decompress(payload)
    if method == 4:
        return lzma.decompress(payload, format=lzma.FORMAT_RAW,
                               filters=[{"id": lzma.FILTER_LZMA2, "dict_size": 1 << 26}]) \
            if False else lzma.LZMADecompressor().decompress(payload)
    die("unknown method %d" % method)


def logical_stream(data, hdr):
    total_raw = 0
    end = None
    for body in read_frames(data, hdr):
        t = body[0]
        if t == 2:
            method, raw_len, crc = struct.unpack_from("<BII", body, 1)
            raw = decompress(method, body[10:], raw_len)
            if len(raw) != raw_len or zlib.crc32(raw) != crc:
                die("block size/CRC mismatch")
            yield raw
        elif t == 3:
            end = struct.unpack_from("<QQ", body, 1)
    if end is None:
        die("no END frame")
    hdr["end"] = end


def entries(data, hdr):
    """Parse records and file bytes out of the logical stream."""
    buf = bytearray()
    it = logical_stream(data, hdr)
    done = False

    def need(n):
        nonlocal done
        while len(buf) < n and not done:
            try:
                buf.extend(next(it))
            except StopIteration:
                done = True
        return len(buf) >= n

    count = fbytes = 0
    while need(1):
        if buf[0] != 1:
            die("bad record marker")
        if not need(34):
            die("stream ends inside a record")
        kind, mode, sec, nsec, size, plen, llen = struct.unpack_from("<BIqIQII", buf, 1)
        if not 1 <= plen <= 65535 or kind not in (1, 2, 3):
            die("bad record")
        if not need(34 + plen + llen):
            die("stream ends inside a record")
        path = bytes(buf[34:34 + plen]).decode("utf-8", "surrogateescape")
        link = bytes(buf[34 + plen:34 + plen + llen]).decode("utf-8", "surrogateescape")
        del buf[:34 + plen + llen]
        content = b""
        if kind == 1:
            if not need(size):
                die("stream ends inside a file")
            content = bytes(buf[:size])
            del buf[:size]
            fbytes += size
        count += 1
        yield dict(kind=kind, mode=mode, mtime=sec, path=path, link=link, size=size, data=content)
    if (count, fbytes) != tuple(hdr.get("end", (None, None))):
        die("END frame counts do not match the stream")


def safe(path):
    parts = path.split("/")
    if path.startswith("/") or "\0" in path or ".." in parts or not path:
        die("unsafe path: %r" % path)
    return path


def main(argv):
    if len(argv) < 3 or argv[1] not in ("list", "extract"):
        die(__doc__)
    pw = None
    if "-p" in argv:
        i = argv.index("-p")
        pw = argv[i + 1]
        del argv[i:i + 2]
    data = open(argv[2], "rb").read()
    hdr = {"password": pw}
    dest = argv[3] if argv[1] == "extract" and len(argv) > 3 else None
    for e in entries(data, hdr):
        safe(e["path"])
        if dest is None:
            print("%s %10d  %s" % ("dfl"[e["kind"] - 2] if e["kind"] > 1 else "-", e["size"], e["path"]))
            continue
        out = os.path.join(dest, e["path"])
        if e["kind"] == 2:
            os.makedirs(out, exist_ok=True)
        elif e["kind"] == 3:
            os.makedirs(os.path.dirname(out), exist_ok=True)
            os.symlink(e["link"], out)
        else:
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with open(out, "wb") as f:
                f.write(e["data"])
            os.chmod(out, e["mode"] & 0o777)


if __name__ == "__main__":
    main(sys.argv)
