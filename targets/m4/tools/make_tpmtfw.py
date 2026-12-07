#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# The encoding is asahi-installer's (asahi_firmware/multitouch.py, MIT), re-implemented here.
"""Turn Apple's trackpad firmware container into the blob the MacBook's MTP coprocessor loads.

  tools/make_tpmtfw.py  Firmware/J715_Multitouch.im4p  firmware/j715/tpmtfw-j715.bin

The input is the `J###_Multitouch.im4p` member of a macOS restore image (IPSW): an IM4P ("mtfw") whose payload is
an XML property list describing the Z2 touch controller's boot script (register writes, firmware "Binary" pieces,
calibration, interface config).  The output has the layout Linux's dockchannel-hid driver expects from
`apple/tpmtfw-j###.bin` (produced by asahi-installer's asahi_firmware/multitouch.py, whose serializer this
re-implements):

    0   "HIDF"
    4   u32 version = 1
    8   u32 header length = 32
    12  u32 blob length
    16  u32 iface_offset  (offset, inside the blob, of the one byte that stands for the interface number)
    20  12 zero bytes
    32  blob: the plist's step array in a CBOR-like encoding

Encoding (all from asahi-installer): dict 0xA0+n (n<16), array 0x80+n (n<24), text 0x60+len or 0x78 len (length
includes the NUL), unsigned ints 1/2/3/5 bytes, True 0xF5, False as integer 0, byte string 0x59 + BE16 length
preceded by 0xD3 filler so its payload is 4-aligned within the blob, None = a single 0x00 byte (the interface
number placeholder).  Dict keys keep the plist's order.

No other tools needed: pure Python (xml.etree), run with the project's python.
"""
import base64
import hashlib
import struct
import sys
import xml.etree.ElementTree as ET


def der_items(data):
    """Return the TLV items inside the outermost SEQUENCE as (tag, start, length)."""
    def tlv(offset):
        tag, length = data[offset], data[offset + 1]
        offset += 2
        if length & 0x80:
            n = length & 0x7F
            length = int.from_bytes(data[offset:offset + n], "big")
            offset += n
        return tag, offset, length

    tag, start, length = tlv(0)
    if tag != 0x30:
        raise ValueError("not a DER SEQUENCE")
    items, offset, end = [], start, start + length
    while offset < end:
        t, s, l = tlv(offset)
        items.append((t, s, l))
        offset = s + l
    return items


def im4p_payload(data):
    items = der_items(data)
    names = [data[s:s + l].decode("ascii") for t, s, l in items[:3]]
    if names[0] != "IM4P" or names[1] != "mtfw":
        raise ValueError(f"expected an IM4P of type 'mtfw', got {names[:2]}")
    tag, start, length = items[3]
    if tag != 0x04:
        raise ValueError("payload is not an OCTET STRING")
    if len(items) > 4:
        raise ValueError("compressed IM4P payloads (LZFSE) are not handled here; this one is plain XML on J715")
    return data[start:start + length]


def plist_to_python(xml_text):
    """Apple 'compacted' XML plist (ID / IDREF sharing) -> python objects, dicts in document order."""
    root = ET.fromstring(xml_text)
    ids = {el.attrib["ID"]: el for el in root.iter() if "ID" in el.attrib}

    def conv(el):
        if "IDREF" in el.attrib:
            el = ids[el.attrib["IDREF"]]
        tag = el.tag
        if tag == "dict":
            kids = list(el)
            return {conv(kids[i]): conv(kids[i + 1]) for i in range(0, len(kids), 2)}
        if tag == "array":
            return [conv(c) for c in el]
        if tag in ("key", "string"):
            return el.text or ""
        if tag == "integer":
            return int(el.text.strip(), 0)
        if tag == "true":
            return True
        if tag == "false":
            return False
        if tag == "data":
            return base64.b64decode("".join((el.text or "").split()))
        raise ValueError(f"unsupported plist element <{tag}>")

    return conv(root)


class Serializer:
    def __init__(self):
        self.out = bytearray()
        self.iface_offset = None

    def put(self, obj):
        out = self.out
        if obj is None:
            if self.iface_offset is not None:
                raise ValueError("more than one interface-number placeholder")
            self.iface_offset = len(out)
            out.append(0)
        elif obj is True:
            out.append(0xF5)
        elif isinstance(obj, dict):
            if len(obj) >= 16:
                raise ValueError("dict with 16 or more keys")
            out.append(0xA0 + len(obj))
            for key, value in obj.items():
                self.put(key)
                self.put(value)
        elif isinstance(obj, list):
            if len(obj) >= 24:
                raise ValueError("array with 24 or more items")
            out.append(0x80 + len(obj))
            for value in obj:
                self.put(value)
        elif isinstance(obj, str):
            raw = obj.encode("utf-8") + b"\0"
            if len(raw) < 24:
                out.append(0x60 + len(raw))
            elif len(raw) <= 255:
                out += bytes([0x78, len(raw)])
            else:
                raise ValueError("string too long")
            out += raw
        elif isinstance(obj, (bytes, bytearray)):
            pad = (4 - ((len(out) + 3) % 4)) % 4  # the 3-byte header ends 4-aligned: payload offset % 4 == 0
            out += b"\xD3" * pad
            if len(obj) > 0xFFFF:
                raise ValueError("byte string over 65535 bytes")
            out += b"\x59" + len(obj).to_bytes(2, "big") + obj
        elif isinstance(obj, int):  # False is an int 0 here, exactly like the Asahi serializer
            if obj < 0 or obj > 0xFFFFFFFF:
                raise ValueError(f"integer {obj} out of range")
            if obj < 24:
                out.append(obj)
            elif obj < 256:
                out += bytes([0x18, obj])
            elif obj < 65536:
                out += b"\x19" + obj.to_bytes(2, "big")
            else:
                out += b"\x1A" + obj.to_bytes(4, "big")
        else:
            raise ValueError(f"cannot serialize {type(obj).__name__}")


def decode(blob):
    """Inverse of Serializer (for the self-check). Returns (object, bytes consumed)."""
    pos = 0

    def get():
        nonlocal pos
        while blob[pos] == 0xD3:
            pos += 1
        b = blob[pos]
        pos += 1
        major, low = b & 0xE0, b & 0x1F
        if major == 0xA0:
            return {get(): get() for _ in range(low)} if low else {}
        if major == 0x80:
            return [get() for _ in range(low)]
        if major == 0x60:
            n = low
            if low == 0x18:
                n = blob[pos]
                pos += 1
            s = blob[pos:pos + n]
            pos += n
            return s[:-1].decode("utf-8")
        if b == 0xF5:
            return True
        if b == 0x59:
            n = int.from_bytes(blob[pos:pos + 2], "big")
            pos += 2
            data = blob[pos:pos + n]
            pos += n
            return bytes(data)
        if b < 24:
            return b
        if b == 0x18:
            pos += 1
            return blob[pos - 1]
        if b == 0x19:
            pos += 2
            return int.from_bytes(blob[pos - 2:pos], "big")
        if b == 0x1A:
            pos += 4
            return int.from_bytes(blob[pos - 4:pos], "big")
        raise ValueError(f"cannot decode byte {b:#x} at {pos - 1}")

    obj = get()
    return obj, pos


def normalise(obj):
    """What a decode() of the serialized form must equal: None and False both become integer 0."""
    if isinstance(obj, dict):
        return {k: normalise(v) for k, v in obj.items()}
    if isinstance(obj, list):
        return [normalise(v) for v in obj]
    if obj is None or obj is False:
        return 0
    return obj


def convert(im4p_bytes):
    payload = im4p_payload(im4p_bytes).rstrip(b"\0")
    plist = plist_to_python(payload.decode("ascii"))
    keys = [k for k in plist if k.startswith("C1FD")]
    if len(keys) != 1:
        raise ValueError(f"expected exactly one C1FD* trackpad entry, found {list(plist)}")
    steps = plist[keys[0]]
    placeholders = 0
    for item in steps:
        if item["Type"] == "Config":
            for iface in item["Config"]["Interface Config"]:
                if "HIDRecorder Descriptor" not in iface:
                    iface["bInterfaceNumber"] = None
                    placeholders += 1
    if placeholders != 1:
        raise ValueError(f"expected one interface-number placeholder, found {placeholders}")
    ser = Serializer()
    ser.put(steps)
    blob = bytes(ser.out)
    if ser.iface_offset is None:
        raise ValueError("no interface-number placeholder serialized")

    back, used = decode(blob)
    if used != len(blob) or back != normalise(steps):
        raise ValueError("self-check failed: decode(serialize(x)) != x")
    header = b"HIDF" + struct.pack("<III", 1, 32, len(blob)) + struct.pack("<I", ser.iface_offset) + bytes(12)
    assert len(header) == 32
    return header + blob, keys[0], len(steps), ser.iface_offset


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    data, key, nsteps, iface_offset = convert(open(sys.argv[1], "rb").read())
    open(sys.argv[2], "wb").write(data)
    blob = data[32:]
    print(f"{key}: {nsteps} steps -> {len(data)} bytes (blob {len(blob)}, interface byte at blob offset "
          f"{iface_offset}, value {blob[iface_offset]:#x}); sha256 {hashlib.sha256(data).hexdigest()}")


if __name__ == "__main__":
    main()
