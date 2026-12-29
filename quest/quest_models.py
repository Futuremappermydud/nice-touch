"""Copy Meta's Touch Plus tracking models out of a Quest 3 system update that you provide.

Nice Touch ships nothing of Meta's. This reads your own copy of a Quest 3 OTA update, a full
update zip given as a file or a URL, and writes the models to your machine:

  python3 -m quest.quest_models q3_53145330037100520.zip
  python3 -m quest.quest_models https://example.com/q3_53145330037100520.zip
  python3 -m quest.quest_models payload.bin          # the zip's payload, or an odm image

Only the ODM partition's filesystem blocks that lead to the models are decompressed. Over
HTTP, with a server that takes range requests, that is a few MB of the 1.3 GB zip; otherwise
the zip is downloaded to a temporary file first. What it writes holds Meta's weights: keep it
private, and don't commit it or pass it on.
"""

import argparse
import bz2
from contextlib import contextmanager
import hashlib
from html.parser import HTMLParser
import http.client
import json
import lzma
import os
import re
import struct
import sys
import tempfile
import urllib.parse
import urllib.error
import urllib.request
import zlib
from pathlib import Path

RUBY = "etc/input_tracking/runtime/eureka/ruby"
MODELS = {
    # The extended-volume pose regression model: controller pose from camera images when few LEDs show.
    "extended_volume_pose_regression": f"{RUBY}/extended_volume_pose_regression/release/torchscript_boltnn/model.ptl",
}
# Files seen so far, by SHA-256. Another file still gets copied, and is reported as unchecked.
KNOWN = {
    "7c26eb59b45e8a077433e1c4b33fd034fc11124419cf2418f6371684e5aa59c4":
        "extended_volume_pose_regression in Quest 3 builds 52433670036000520 and 53145330037100520",
}
DEFAULT_OUT = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local/state") / "nice-touch/quest-models"
USER_AGENT = "nice-touch-quest-models/1"
TESTED_BUILDS = ("53145330037100520", "52433670036000520")


class Failure(Exception):
    pass


def https_url(url):
    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme != "https" or not parsed.hostname or parsed.username is not None:
        raise Failure("expected an HTTPS firmware URL without embedded credentials")
    return parsed


class SecureRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if req.type == "https":
            https_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def fetch(request, timeout):
    if request.type == "https":
        https_url(request.full_url)
    return urllib.request.build_opener(SecureRedirect).open(request, timeout=timeout)


class FirmwareLinks(HTMLParser):
    """Quest 3 archive links can identify the build by ZIP filename or link text."""

    def __init__(self, page):
        super().__init__()
        self.page = page
        self.builds = {}
        self.href = None

    def handle_starttag(self, tag, attrs):
        if tag == "a":
            self.href = dict(attrs).get("href")
            self.label = ""

    def handle_data(self, data):
        if self.href:
            self.label += data

    def handle_endtag(self, tag):
        if tag != "a" or not self.href:
            return
        url = urllib.parse.urljoin(self.page, self.href)
        self.href = None
        parsed = urllib.parse.urlsplit(url)
        if parsed.scheme != "https" or not parsed.hostname or parsed.username is not None:
            return
        filename = urllib.parse.unquote(parsed.path.rpartition("/")[2])
        match = re.fullmatch(r"(?:q3_)?([0-9]{10,20})\.zip", filename, re.I)
        if not match and not filename.lower().endswith(".zip"):
            match = re.fullmatch(r"([0-9]{10,20})", self.label.strip())
        if match:
            self.builds.setdefault(match[1], url)

    def select(self):
        if not self.builds:
            raise Failure("no HTTPS Quest 3 builds found on Quest_3_firmware. Try a direct ZIP instead")
        build = next((b for b in TESTED_BUILDS if b in self.builds), None)
        if not build:
            build = max(self.builds, key=int)
            print("No tested build listed. Trying the newest listed build.", flush=True)
        print(f"Selected Quest 3 build {build}", flush=True)
        return self.builds[build]


def archive_update(base):
    parts = https_url(base)
    path = parts.path.rstrip("/")
    if path.lower().endswith(".zip"):
        return base
    if not path.endswith("/Quest_3_firmware"):
        path += "/Quest_3_firmware"
    page = parts._replace(path=path, fragment="").geturl()
    request = urllib.request.Request(page, headers={"User-Agent": USER_AGENT})
    with fetch(request, timeout=60) as reply:
        links = FirmwareLinks(reply.geturl())
        data = reply.read(4 * 1024 * 1024 + 1)
        if len(data) > 4 * 1024 * 1024:
            raise Failure("firmware index too large. Use a direct ZIP instead")
        links.feed(data.decode("utf-8", "replace"))
        links.close()
    return links.select()


# ---------------------------------------------------------------- byte sources

class LocalFile:
    def __init__(self, path):
        self.file = open(path, "rb")
        self.size = os.fstat(self.file.fileno()).st_size

    def read(self, offset, count):
        self.file.seek(offset)
        data = self.file.read(count)
        if len(data) != count:
            raise Failure(f"file ends at {self.size} bytes, wanted {offset + count}")
        return data


class RangeUrl:
    """Random access over HTTP range requests, or None from open() if the server refuses them."""

    def __init__(self, url, size):
        self.url, self.size, self.fetched = url, size, 0

    @classmethod
    def open(cls, url):
        try:
            probe = fetch(cls.request(url, 0, 0), timeout=60)
        except urllib.error.HTTPError as error:
            if error.code not in (400, 416):
                raise
            error.close()
            return None
        with probe as reply:
            if reply.status != 206:
                return None
            total = reply.headers.get("Content-Range", "").rpartition("/")[2]
            return cls(url, int(total)) if total.isdigit() else None

    @staticmethod
    def request(url, first, last):
        return urllib.request.Request(url, headers={"Range": f"bytes={first}-{last}", "User-Agent": USER_AGENT})

    def read(self, offset, count):
        if count <= 0:
            return b""
        for attempt in range(4):
            try:
                with fetch(self.request(self.url, offset, offset + count - 1), timeout=120) as reply:
                    requested = f"bytes {offset}-{offset + count - 1}/{self.size}"
                    if reply.status != 206 or reply.headers.get("Content-Range") != requested:
                        continue
                    data = reply.read(count + 1)
                if len(data) == count:
                    self.fetched += count
                    return data
            except OSError as error:
                if attempt == 3:
                    raise Failure(f"reading the update failed: {error}") from error
        raise Failure("the server returned the wrong bytes for a range request")


def download(url, folder):
    """The whole file, for servers without range requests. Returns its path in `folder`."""
    request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    handle, path = tempfile.mkstemp(prefix=".update-", suffix=".zip", dir=folder)
    done = 0
    try:
        with os.fdopen(handle, "wb") as out, fetch(request, timeout=120) as reply:
            total = int(reply.headers.get("Content-Length") or 0)
            while chunk := reply.read(1 << 20):
                out.write(chunk)
                done += len(chunk)
                if total and done * 10 // total != (done - len(chunk)) * 10 // total:
                    print(f"  downloaded {done * 100 // total}%", flush=True)
    except BaseException:
        os.unlink(path)
        raise
    return path


class Slice:
    def __init__(self, source, offset, size):
        self.source, self.offset, self.size = source, offset, size

    def read(self, offset, count):
        return self.source.read(self.offset + offset, count)


# ---------------------------------------------------------------- zip

def zip_entries(source):
    """{name: (local header offset, compressed size, size, method)} from the central directory."""
    tail = source.read(max(0, source.size - 65558), min(source.size, 65558))
    end = tail.rfind(b"PK\x05\x06")
    if end < 0:
        raise Failure("not a zip file")
    count, directory_size, directory = struct.unpack_from("<HII", tail, end + 10)
    locator = tail.rfind(b"PK\x06\x07", 0, end)
    if locator >= 0:  # zip64
        record = struct.unpack_from("<Q", tail, locator + 8)[0]
        zip64 = source.read(record, 56)
        if zip64[:4] != b"PK\x06\x06":
            raise Failure("damaged zip64 record")
        count, directory_size, directory = struct.unpack_from("<QQQ", zip64, 32)
    data = source.read(directory, directory_size)
    entries, at = {}, 0
    for _ in range(count):
        if data[at:at + 4] != b"PK\x01\x02":
            raise Failure("damaged zip directory")
        method = struct.unpack_from("<H", data, at + 10)[0]
        packed, size = struct.unpack_from("<II", data, at + 20)
        name_length, extra_length, comment_length = struct.unpack_from("<HHH", data, at + 28)
        local = struct.unpack_from("<I", data, at + 42)[0]
        name = data[at + 46:at + 46 + name_length].decode("utf-8", "replace")
        extra = data[at + 46 + name_length:at + 46 + name_length + extra_length]
        field = 0
        while field + 4 <= len(extra):
            kind, length = struct.unpack_from("<HH", extra, field)
            if kind == 1:  # zip64 sizes and offset, in this order, only for fields that overflowed
                values = list(struct.unpack_from(f"<{length // 8}Q", extra, field + 4))
                if size == 0xFFFFFFFF:
                    size = values.pop(0)
                if packed == 0xFFFFFFFF:
                    packed = values.pop(0)
                if local == 0xFFFFFFFF:
                    local = values.pop(0)
            field += 4 + length
        entries[name] = (local, packed, size, method)
        at += 46 + name_length + extra_length + comment_length
    return entries


def zip_member(source, entry):
    local, packed, size, method = entry
    header = source.read(local, 30)
    if header[:4] != b"PK\x03\x04":
        raise Failure("damaged zip entry")
    start = local + 30 + sum(struct.unpack_from("<HH", header, 26))
    return start, packed, size, method


# ---------------------------------------------------------------- payload.bin

def protobuf(data):
    """(field, value) pairs; varints as ints, length-delimited fields as bytes."""
    at = 0

    def varint():
        nonlocal at
        value = shift = 0
        while True:
            if at >= len(data) or shift >= 70:
                raise Failure("invalid protobuf varint")
            byte = data[at]
            at += 1
            value |= (byte & 0x7F) << shift
            shift += 7
            if byte < 0x80:
                return value

    while at < len(data):
        key = varint()
        kind = key & 7
        if kind == 0:
            yield key >> 3, varint()
        elif kind == 2:
            length = varint()
            if length > len(data) - at:
                raise Failure("truncated protobuf field")
            yield key >> 3, data[at:at + length]
            at += length
        elif kind in (1, 5):
            at += 8 if kind == 1 else 4
        else:
            raise Failure(f"unexpected protobuf wire type {kind} in payload.bin")


class Partition:
    """One partition of a full OTA payload, decompressing only the operations that are read."""

    REPLACE, REPLACE_BZ, ZERO, DISCARD, REPLACE_XZ = 0, 1, 6, 7, 8

    def __init__(self, payload, name):
        header = payload.read(0, 24)
        if header[:4] != b"CrAU":
            raise Failure("payload.bin has no CrAU header")
        version, manifest_size = struct.unpack(">QQ", header[4:20])
        if version != 2:
            raise Failure(f"payload.bin version {version} isn't supported")
        signature_size = struct.unpack(">I", header[20:24])[0]
        manifest = payload.read(24, manifest_size)
        self.payload, self.data = payload, 24 + manifest_size + signature_size
        self.block = 4096
        self.operations = []  # (first block, block count, type, data offset, data length, extents)
        names = []
        for field, value in protobuf(manifest):
            if field == 3:
                self.block = value
            elif field == 13:
                partition = dict(protobuf(value)).get(1, b"").decode()
                names.append(partition)
                if partition == name:
                    self.load([v for f, v in protobuf(value) if f == 8])
        if self.block <= 0 or self.block > 65536:
            raise Failure("invalid payload block size")
        if not self.operations:
            raise Failure(f"no {name} partition in payload.bin (it has {', '.join(names)})")
        self.operations.sort()
        self.size = (self.operations[-1][0] + self.operations[-1][1]) * self.block
        self.cache = {}

    def load(self, operations):
        for operation in operations:
            fields = list(protobuf(operation))
            values = dict(fields)
            kind = values.get(1, 0)
            if kind not in (self.REPLACE, self.REPLACE_BZ, self.ZERO, self.DISCARD, self.REPLACE_XZ):
                raise Failure("this is an incremental update; a full update zip is needed")
            extents = [(e.get(1, 0), e.get(2, 0)) for e in (dict(protobuf(v)) for f, v in fields if f == 6)]
            for start, count in extents:
                self.operations.append((start, count, kind, values.get(2, 0), values.get(3, 0), tuple(extents)))

    def blocks(self, operation):
        start, count, kind, offset, length, extents = operation
        key = (offset, extents)
        if key not in self.cache:
            if kind in (self.ZERO, self.DISCARD):
                data = bytes(sum(n for _, n in extents) * self.block)
            else:
                data = self.payload.read(self.data + offset, length)
                data = lzma.decompress(data) if kind == self.REPLACE_XZ else bz2.decompress(data) if kind == self.REPLACE_BZ else data
            if len(data) != sum(n for _, n in extents) * self.block:
                raise Failure("wrong decompressed payload operation size")
            if len(self.cache) > 16:
                self.cache.clear()
            self.cache[key] = data
        data = self.cache[key]
        skip = 0  # the operation's output runs through its extents in order
        for first, n in extents:
            if first == start:
                return data[skip * self.block:(skip + count) * self.block]
            skip += n
        raise AssertionError("extent not in its operation")

    def read(self, offset, count):
        out = bytearray()
        while count > 0:
            block = offset // self.block
            low, high = 0, len(self.operations)
            while low < high:  # last operation starting at or before the block
                middle = (low + high) // 2
                if self.operations[middle][0] <= block:
                    low = middle + 1
                else:
                    high = middle
            operation = self.operations[low - 1] if low else None
            if not operation or block >= operation[0] + operation[1]:
                raise Failure(f"block {block} isn't in the update")
            data = self.blocks(operation)
            at = offset - operation[0] * self.block
            piece = data[at:at + count]
            out += piece
            offset += len(piece)
            count -= len(piece)
        return bytes(out)


# ---------------------------------------------------------------- ext4 (read only)

class Ext4:
    def __init__(self, device):
        self.device = device
        superblock = device.read(1024, 1024)
        if struct.unpack_from("<I", superblock, 0)[0] == 0xE0F5E1E2:
            raise Failure("this ODM image is EROFS, which isn't supported yet")
        if struct.unpack_from("<H", superblock, 56)[0] != 0xEF53:
            raise Failure("the ODM partition isn't ext4")
        block_shift = struct.unpack_from("<I", superblock, 24)[0]
        if block_shift > 6:
            raise Failure("invalid ext4 block size")
        self.block = 1024 << block_shift
        self.per_group = struct.unpack_from("<I", superblock, 40)[0]
        self.inode_size = struct.unpack_from("<H", superblock, 88)[0]
        if not self.per_group or not 128 <= self.inode_size <= self.block:
            raise Failure("invalid ext4 inode geometry")
        wide = struct.unpack_from("<I", superblock, 96)[0] & 0x80
        self.descriptor = struct.unpack_from("<H", superblock, 254)[0] if wide else 32
        self.descriptors = (struct.unpack_from("<I", superblock, 20)[0] + 1) * self.block

    def inode(self, number):
        group, index = divmod(number - 1, self.per_group)
        descriptor = self.device.read(self.descriptors + group * self.descriptor, self.descriptor)
        table = struct.unpack_from("<I", descriptor, 8)[0]
        if self.descriptor >= 64:
            table |= struct.unpack_from("<I", descriptor, 0x28)[0] << 32
        return self.device.read(table * self.block + index * self.inode_size, self.inode_size)

    def extents(self, node, out, max_depth=5):
        magic, count, _, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != 0xF30A or depth > max_depth or (count + 1) * 12 > len(node):
            raise Failure("damaged ext4 extent tree")
        for k in range(count):
            entry = node[12 + 12 * k:24 + 12 * k]
            if depth == 0:
                logical, length, high, low = struct.unpack("<IHHI", entry)
                if length <= 32768:  # longer ones are unwritten: they read as zeros
                    out.append((logical, (high << 32) | low, length))
            else:
                low, high = struct.unpack_from("<IH", entry, 4)
                self.extents(self.device.read(((high << 32) | low) * self.block, self.block), out, depth - 1)
        return out

    def contents(self, number):
        inode = self.inode(number)
        size = struct.unpack_from("<I", inode, 4)[0] | struct.unpack_from("<I", inode, 108)[0] << 32
        flags = struct.unpack_from("<I", inode, 32)[0]
        if flags & 0x10000000:  # inline data
            return inode[40:40 + size]
        if not flags & 0x80000:
            raise Failure("ext4 files without extents aren't supported")
        if size > min(self.device.size, 128 << 20):
            raise Failure("unexpectedly large file in ODM image")
        out = bytearray(size)
        for logical, physical, length in self.extents(inode[40:100], []):
            at = logical * self.block
            if at < size:
                piece = self.device.read(physical * self.block, min(length * self.block, size - at))
                out[at:at + len(piece)] = piece
        return bytes(out)

    def lookup(self, path):
        number = 2
        for name in path.split("/"):
            listing, at, found = self.contents(number), 0, None
            while at + 8 <= len(listing):
                child, length, name_length = struct.unpack_from("<IHB", listing, at)
                if length < 8:
                    break
                if child and listing[at + 8:at + 8 + name_length].decode("utf-8", "replace") == name:
                    found = child
                    break
                at += length
            if found is None:
                return None
            number = found
        return number

    def read(self, path):
        number = self.lookup(path)
        return None if number is None else self.contents(number)


# ---------------------------------------------------------------- source to models

@contextmanager
def open_source(where, scratch):
    """The ODM filesystem from a zip, payload.bin or ODM image, local or at a URL."""
    remote = urllib.parse.urlsplit(where).scheme in ("http", "https")
    source = temporary = None
    if remote:
        try:
            source = RangeUrl.open(where)
        except OSError as error:
            raise Failure(f"couldn't reach the update: {error}") from error
        if source is None:
            print("The server doesn't take range requests: downloading the whole update first.", flush=True)
            temporary = download(where, scratch)
            source = LocalFile(temporary)
    else:
        if not os.path.isfile(where):
            raise Failure(f"{where} isn't a file")
        source = LocalFile(where)
    try:
        yield filesystem(source)
    finally:
        if isinstance(source, LocalFile):
            source.file.close()
        if temporary:
            os.unlink(temporary)


def filesystem(source):
    magic = source.read(0, 4)
    if magic == b"PK\x03\x04":
        entries = zip_entries(source)
        if "payload.bin" not in entries:
            raise Failure("this zip has no payload.bin: it isn't an OTA update")
        start, packed, size, method = zip_member(source, entries["payload.bin"])
        if method != 0:
            raise Failure("payload.bin is compressed inside the zip")
        build = None
        if "META-INF/com/android/metadata" in entries:
            m_start, m_packed, _, m_method = zip_member(source, entries["META-INF/com/android/metadata"])
            raw = source.read(m_start, m_packed)
            text = (zlib.decompress(raw, -15) if m_method == 8 else raw).decode("utf-8", "replace")
            for line in text.splitlines():
                if line.startswith("post-build-incremental="):
                    build = line.partition("=")[2].strip()
        return Ext4(Partition(Slice(source, start, size), "odm")), build, source
    if magic == b"CrAU":
        return Ext4(Partition(source, "odm")), None, source
    return Ext4(source), None, source


def build_number(fs):
    props = fs.read("etc/build.prop") or b""
    for line in props.decode("utf-8", "replace").splitlines():
        if line.startswith("ro.odm.build.version.incremental="):
            return line.partition("=")[2].strip()
    return None


def write_atomic(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    handle, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(handle, "wb") as out:
            out.write(data)
        os.replace(temporary, path)
    except BaseException:
        os.unlink(temporary)
        raise


def described(where):
    """The source as recorded: a URL without its query, which may hold a token."""
    parts = urllib.parse.urlsplit(where)
    if parts.scheme in ("http", "https"):
        return urllib.parse.urlunsplit((parts.scheme, parts.hostname or "", parts.path, "", ""))
    return os.path.basename(where)


def extract(where, out):
    out.mkdir(parents=True, exist_ok=True)
    with open_source(where, out) as (fs, build, source):
        build = build_number(fs) or build
        print(f"Quest build {build or 'unknown'}", flush=True)
        written = []
        for name, path in MODELS.items():
            data = fs.read(path)
            if data is None:
                raise Failure(f"/odm/{path} isn't in this update: is it a Quest 3 or 3S update?")
            digest = hashlib.sha256(data).hexdigest()
            folder = out / name
            write_atomic(folder / Path(path).name, data)
            note = {"build": build, "source": described(where), "path": f"/odm/{path}", "sha256": digest,
                    "known": digest in KNOWN}
            write_atomic(folder / "source.json", (json.dumps(note, indent=2) + "\n").encode())
            print(f"{name}: {len(data):,} bytes -> {folder / Path(path).name}"
                  f" ({'a known file' if digest in KNOWN else 'a file not checked before: it may not work yet'})")
            written.append(folder)
        if isinstance(source, RangeUrl):
            print(f"Read {source.fetched / 1e6:.1f} MB of the {source.size / 1e9:.2f} GB update.")
        return written


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], epilog=__doc__.split("\n\n", 1)[1],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("update", help="Quest 3 OTA update: a full update zip, its payload.bin or an ODM image, as a path or URL")
    parser.add_argument("--archive", action="store_true", help="resolve a firmware archive HTTPS base URL via Quest_3_firmware")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help=f"where to write the models (default {DEFAULT_OUT})")
    args = parser.parse_args()
    try:
        update = archive_update(args.update) if args.archive else args.update
        extract(update, args.out.expanduser())
    except (Failure, OSError, http.client.HTTPException, lzma.LZMAError, ValueError, struct.error, IndexError, zlib.error) as error:
        parser.exit(1, f"error: {error}\n")


if __name__ == "__main__":
    main()
