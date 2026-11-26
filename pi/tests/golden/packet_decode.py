#!/usr/bin/env python3
"""패킷 해석(C++ src/interpret/packet)의 골든 기대값을 Python 원본으로 만드는 스크립트입니다.

Python legacy/packet_monitor_core.py 를 실제로 돌려 다음을 tests/data/packet/ 에 쓴다.
- decode_cases.jsonl: decode(raw, direction, port, player_id) 의 결과(또는 예외 종류·문구). opcode·길이 분기마다
  구조가 맞는 본문과 깨진 본문을 무작위로 만든다.
- monitor_cases.jsonl: 가짜 TCP 패킷 열(SYN, 순서 뒤바뀜, 중복, 겹침, seq 감김, FIN/RST, 재접속, 여러 연결, 4011)과
  MonitorDecoder 가 낸 레코드 열. 한 줄이 시나리오 하나다.
- capture.pcapng + pcapng_packets.jsonl + pcapng_records.jsonl: read_pcapng 와 MonitorDecoder(live=False) 결과.
로컬 시간 문자열(time)을 고정하려고 TZ=KST-9 로 돌린다(C++ 테스트도 같은 TZ 를 쓴다).
실행: python3 pi/tests/golden/packet_decode.py
"""
import json
import os
import random
import struct
import sys
import time
from pathlib import Path

os.environ["TZ"] = "KST-9"
time.tzset()

PI = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(PI / "legacy"))

import packet_monitor_core as core  # noqa: E402
from gersang_pcap_offline_decoder import Packet, read_pcapng  # noqa: E402

OUT = PI / "tests" / "data" / "packet"
MASK = core.SHORT_CLIENT_MASK
LOOKUP = core.game_lookup()
MAP_KEYS = sorted(int(k) for k in LOOKUP["maps"])
ITEM_KEYS = sorted(int(k) for k in LOOKUP["items"])
PORTAL_POINTS = [tuple(p["start"]) for p in LOOKUP["portals"]] + [tuple(p["destination"]) for p in LOOKUP["portals"]]

rng = random.Random(20261126)


# ---------------------------------------------------------------- 바이트 도구

def rbytes(n):
    return bytes(rng.randrange(256) for _ in range(n))


def u16(v):
    return struct.pack("<H", v & 0xFFFF)


def u32(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


def u64(v):
    return struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF)


def uleb_encode(value, pad=0):
    """ULEB128 인코딩. pad 가 있으면 끝에 0 바이트를 더한 비최소 인코딩을 만든다."""
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            break
    if pad:
        out[-1] |= 0x80
        out.append(0)
    return bytes(out)


def korean(n):
    chars = []
    for _ in range(n):
        if rng.random() < 0.2:
            chars.append(rng.choice("abcXYZ0129 "))
        else:
            chars.append(chr(rng.randrange(0xAC00, 0xD7A4)))
    return "".join(chars).encode("cp949")


def text_field(size, valid=True):
    """size 바이트 칸에 NUL 로 끝나는 cp949 문자열(또는 깨진 바이트)을 채운다."""
    if valid:
        raw = korean(rng.randrange(0, max(1, size // 2)))[: size - 1]
        # cp949 2바이트 문자 중간에서 잘렸으면 한 바이트 더 버린다
        try:
            raw.decode("cp949")
        except UnicodeDecodeError:
            raw = raw[:-1]
    else:
        raw = bytes(rng.choice([0x80, 0xFF, 0xC8, 0xA1, 0x81]) for _ in range(rng.randrange(1, max(2, size - 1))))
        raw = raw[: size - 1]
    tail = b"\0" + (rbytes(size - len(raw) - 1) if rng.random() < 0.5 else bytes(size - len(raw) - 1))
    return raw + tail


def s2c(opcode, body, length=None):
    total = 7 + len(body) if length is None else length
    return u16(total) + b"\0" + u32(opcode) + body


def masked(view):
    return bytes(v ^ MASK[i % len(MASK)] for i, v in enumerate(view))


def c2s(view, first=None, third=None, last=None):
    """C2S 8000 메시지: raw[0:2] 길이, raw[2] 임의, raw[3:-1] 마스크된 view, 마지막 검사 바이트."""
    n = len(view) + 4
    head = u16(n) if first is None else first
    return head + bytes([rng.randrange(256) if third is None else third]) + masked(view) + bytes(
        [rng.randrange(256) if last is None else last])


def mutate(raw):
    raw = bytearray(raw)
    choice = rng.randrange(5)
    if choice == 0 and raw:
        raw[rng.randrange(len(raw))] ^= 1 << rng.randrange(8)
    elif choice == 1 and raw:
        del raw[rng.randrange(len(raw)):]
    elif choice == 2:
        raw += rbytes(rng.randrange(1, 6))
    elif choice == 3 and len(raw) > 7:
        i = rng.randrange(7, len(raw))
        raw[i] = rng.choice([0, 0xFF, 0x80, 1])
    elif raw:
        raw[rng.randrange(len(raw))] = rng.randrange(256)
    return bytes(raw)


# ---------------------------------------------------------------- 단위 해석 사례

cases = []


def add(raw, direction, port, player_id=None, note=""):
    entry = {"raw": raw.hex(), "direction": direction, "port": port, "player_id": player_id, "note": note}
    try:
        opcode, result = core.decode(raw, direction, port, player_id)
        entry["opcode"] = opcode
        entry["result"] = json.loads(json.dumps(result, ensure_ascii=False))
    except Exception as error:  # noqa: BLE001 - 모든 예외 종류를 기록한다
        entry["error"] = {"type": type(error).__name__, "message": str(error),
                          "value_error": isinstance(error, ValueError)}
    cases.append(entry)


def add_s2c(opcode, make_body, count=60, note=None, player_ids=(None,)):
    note = note or f"s2c_{opcode:04X}"
    for _ in range(count):
        body = make_body()
        raw = s2c(opcode, body)
        pid = rng.choice(player_ids)
        add(raw, "S2C", 8000, pid, note)
        add(mutate(raw), "S2C", 8000, pid, note + "_mutated")
        if rng.random() < 0.3:
            add(s2c(opcode, rbytes(len(body))), "S2C", 8000, pid, note + "_random")


def map_index(valid=True):
    return rng.choice(MAP_KEYS) if valid and rng.random() < 0.8 else rng.randrange(0, 65536)


def item_id():
    return rng.choice(ITEM_KEYS) if rng.random() < 0.7 else rng.randrange(0, 1 << 32)


def gen_position_updates():
    count = rng.randrange(0, 5)
    out = bytearray([count])
    for _ in range(count):
        for _ in range(3):
            r = rng.random()
            if r < 0.05:
                out += uleb_encode(rng.randrange(0, 128), pad=1)  # 비최소
            elif r < 0.08:
                out += uleb_encode(rng.randrange(1 << 32, 1 << 35))  # 32비트 초과
            else:
                out += uleb_encode(rng.choice([rng.randrange(0, 128), rng.randrange(0, 1 << 16),
                                               rng.randrange(0, 1 << 32)]))
        out.append(rng.randrange(256))
    if rng.random() < 0.1:
        out += rbytes(1)
    if rng.random() < 0.05:
        out = out[:-1]
    return bytes(out)


def gen_0407():
    entities = rng.choice([0, 1, 1, 2, 3, 5])
    tail_count = rng.randrange(0, 3)
    records = bytearray()
    player = rng.randrange(1, 0x8000)
    for i in range(max(entities, 0)):
        ident = (rng.choice(MAP_KEYS) << 16) | (player if i == 0 or rng.random() < 0.2 else rng.randrange(1, 0xFFFF))
        if rng.random() < 0.3 and PORTAL_POINTS:
            _, x, y = rng.choice(PORTAL_POINTS)
        else:
            x, y = rng.randrange(0, 2000), rng.randrange(0, 2000)
        records += struct.pack("<IHHB", ident, x, y, rng.choice([0x42, 0x43, 0x44, 0x49])) + rbytes(rng.randrange(0, 60))
    body = bytes(4) + rbytes(4) + bytes(4) + struct.pack("<HH", entities, tail_count) + rbytes(4) + records
    if entities >= 2 and rng.random() < 0.3:
        body = bytearray(body + bytes(max(0, 60 - len(body))))
        body[28:30] = b"\x4d\x46"
        body[42 + 8] = rng.choice([0x42, 0x43])
        body = bytes(body)
    body += bytes(60) + rbytes(12 * tail_count)
    if rng.random() < 0.1:
        body = body[: 20 + entities * 9 + 12 * tail_count - 1]
    gen_0407.player = player
    return body


def gen_03f8():
    entities = rng.choice([0, 1, 2, 3])
    id_count = rng.randrange(0, 4)
    tail_count = rng.randrange(0, 3)
    ids = b"".join(u16(rng.randrange(65536)) for _ in range(id_count))
    if rng.random() < 0.7:
        records = b"".join(struct.pack("<IHHBB", rng.randrange(1 << 32), rng.randrange(2000), rng.randrange(2000),
                                       rng.choice([0x44, 0x48, 0x49, 0x4A, 0x4D, 0x42] if rng.random() < 0.3
                                                  else [0x44, 0x49]), rng.randrange(256)) + rbytes(12)
                           for _ in range(entities))
    else:
        records = rbytes(rng.randrange(0, 50))
    return struct.pack("<4H", entities, id_count, tail_count, rng.randrange(65536)) + ids + records + rbytes(12 * tail_count)


def battle_entry_body(slots=None, even=True, length=None):
    slots = slots or rng.choice([10, 12, 7])
    body = bytearray(rbytes(6200 if length is None else length))
    body[0:4] = b"\x02\0\0\0"
    if length is not None and length < 6065:
        body[6:12] = b"\x02\0\0\0\0\0"
    occupied = sorted(rng.sample(range(12), slots))
    types = [rng.randrange(1, 0x200) if i in occupied else 0 for i in range(12)]
    body[62:86] = struct.pack("<12H", *types)
    body[86:98] = bytes(i if types[i] else 0 for i in range(12))
    fields = [rng.randrange(0, 1 << 40) * (2 if even else 1) + (0 if even else 1) for _ in range(12 * 27)]
    encoded = b"".join(uleb_encode(v) for v in fields)
    body[98:98 + len(encoded)] = encoded
    return bytes(body), fields, types


def battle_result_body(slots=None, even=True, values=None):
    slots = slots or rng.choice([10, 12, 8])
    count = 34 + (slots - 1) * 16
    fields = [rng.randrange(0, 1 << 40) for _ in range(count)]
    if values:
        fields[2] = values[0] * 2
        for k, v in enumerate(values[1:]):
            fields[36 + 16 * k] = v * 2
    elif even:
        fields[2] = fields[2] * 2
        for k in range(36, count, 16):
            fields[k] *= 2
    encoded = b"".join(uleb_encode(v) for v in fields)
    minimum = 611 if slots == 12 else 365
    filler = rbytes(max(0, minimum - 2 - len(encoded)) + rng.randrange(0, 40))
    filler = filler[:-1] + bytes([rng.randrange(0, 128)]) if filler else bytes([5])
    return bytes([1, slots]) + filler + encoded


def gen_speech(repeating=None, valid=True):
    repeating = rng.random() < 0.5 if repeating is None else repeating
    name = korean(rng.randrange(1, 6)) + b"\0"
    text = (b"0" if repeating else b"") + korean(rng.randrange(0, 10)) + b"\0"
    if not valid:
        text = rng.choice([b"", b"\0", b"1abc\0", b"0\x80\0", b"0abc", text[:-1]])
    head = bytes([0x0E if repeating else 0x0C, 0]) + u32(rng.randrange(1 << 32)) + u16(len(name))
    tl = len(text) if rng.random() < 0.9 else len(text) + 1
    raw = head + name + u16(tl) + text
    return u16(len(raw) + 2) + raw


def build_decode_cases():
    # --- S2C 8000 분기
    add_s2c(0x03EE, gen_position_updates, 150)
    add_s2c(0x2F28, lambda: bytes(2) + rbytes(2) if rng.random() < 0.8 else rbytes(4))
    add_s2c(0x1BAE, lambda: u32(1 if rng.random() < 0.8 else 2) + u32(item_id()) + u32(rng.randrange(1 << 32))
            + u64(rng.randrange(1 << 64)) + u32(rng.choice([item_id(), rng.randrange(1 << 32)])) + u32(rng.randrange(99)))
    add_s2c(0x0619, lambda: u16(rng.randrange(65536)) + u16(rng.choice([0, 1, 2])))
    add_s2c(0x0622, lambda: rbytes(4), 20)
    add_s2c(0x0623, lambda: rbytes(4), 20)

    def gen_328c():
        count = rng.randrange(0, 5)
        recs = b"".join(struct.pack("<HHIII", rng.randrange(65536), map_index(), rng.randrange(1 << 32),
                                    rng.randrange(1 << 32), rng.randrange(1 << 32)) for _ in range(count))
        if rng.random() < 0.15:
            recs = recs[:-1] if recs else b"x"
        return bytes([0, count, 0, 0]) + recs
    add_s2c(0x328C, gen_328c)
    add_s2c(0x0709, lambda: bytes(4) + struct.pack("<HHH", map_index(), rng.randrange(2000), rng.randrange(2000))
            + rbytes(rng.randrange(10, 30)))

    def gen_0643():
        body = u16(rng.randrange(65536)) + text_field(11, rng.random() < 0.8) + u16(rng.randrange(65536)) + b"\0"
        return body + text_field(rng.randrange(1, 40), rng.random() < 0.8)
    add_s2c(0x0643, gen_0643, 80)
    add_s2c(0x30FA, lambda: struct.pack("<5I", rng.choice([0, 0, 1]), rng.randrange(1 << 32), rng.choice([15, 15, 3]),
                                        rng.choice([15, 15, 4]), rng.choice([0, 1, 2])))
    add_s2c(0x03FE, lambda: struct.pack("<HHII", rng.randrange(2000), rng.randrange(2000), item_id(), rng.randrange(1 << 32)))
    add_s2c(0x044D, lambda: struct.pack("<14H", *[rng.choice([0, 0, rng.randrange(65536)]) for _ in range(14)]))

    def gen_044e():
        n = rng.randrange(3, 10)
        count = rng.randrange(0, n + 1)
        values = [rng.randrange(1, 300) for _ in range(count)] + [0] * (n - 1 - count) + [rng.randrange(1 << 32)]
        if rng.random() < 0.2 and n - 1 > count:
            values[count] = 5
        return struct.pack(f"<{n}I", count, *values[: n - 1])
    add_s2c(0x044E, gen_044e)
    add_s2c(0x306B, lambda: text_field(20, rng.random() < 0.8) + rbytes(8) if rng.random() < 0.9 else rbytes(28))
    for (op, length) in core.SCREEN_RESPONSES:
        add_s2c(op, lambda length=length: rbytes(length), 2, note="screen_response")
    for length in (44, 1580):
        add_s2c(0x3002, lambda length=length: rbytes(length), 2)
    add_s2c(0x309F, lambda: rbytes(16), 3)
    add_s2c(0x2F1C, lambda: b"\xff" * 4 + rbytes(8), 10)

    def gen_list(item_size, count_at, header, scale=None):
        def make():
            count = rng.randrange(0, 5)
            records = b"".join(rbytes(item_size) if scale is None else (u32(item_id()) + rbytes(item_size - 4))
                               for _ in range(count))
            head = bytearray(rbytes(header))
            declared = count if rng.random() < 0.85 else count + 1
            head[count_at[0]:count_at[1]] = declared.to_bytes(count_at[1] - count_at[0], "little")
            return bytes(head) + records
        return make
    add_s2c(0x0B5C, gen_list(8, (0, 4), 4, scale=True))
    add_s2c(0x2FBC, gen_list(8, (0, 4), 4))
    add_s2c(0x327B, gen_list(12, (6, 8), 8, scale=True))

    def gen_321f():
        count = rng.randrange(0, 4)
        recs = b"".join(u32(rng.randrange(1 << 32)) + u32(item_id()) + rbytes(40) for _ in range(count))
        return rbytes(2) + u16(count if rng.random() < 0.85 else count + 2) + recs
    add_s2c(0x321F, gen_321f)

    def gen_1f85():
        slots = bytearray(1200)
        for _ in range(rng.randrange(0, 6)):
            i = rng.randrange(100)
            slots[i * 12:i * 12 + 12] = struct.pack("<III", rng.randrange(1, 1 << 32), rng.randrange(99), rng.randrange(9))
        return bytes(4) + bytes(slots)
    add_s2c(0x1F85, gen_1f85, 10)
    add_s2c(0x3281, lambda: u32(rng.randrange(99)) + u32(1) + u32(rng.randrange(1 << 32)), 10)
    for _ in range(150):
        body = gen_0407()
        pid = rng.choice([None, gen_0407.player, gen_0407.player, rng.randrange(1, 0x8000)])
        raw = s2c(0x0407, body)
        add(raw, "S2C", 8000, pid, "s2c_0407")
        add(mutate(raw), "S2C", 8000, pid, "s2c_0407_mutated")
    add_s2c(0x0A29, lambda: bytes(4) + u64(rng.randrange(1 << 64)) + u64(rng.randrange(1 << 64)), 10)
    add_s2c(0x0A2B, lambda: bytes(4) + u64(rng.randrange(1 << 64)) + u64(rng.randrange(1 << 64)), 10)

    def gen_0645():
        body = bytearray(rbytes(60))
        body[0:4] = bytes(4)
        body[28:40] = text_field(12, rng.random() < 0.7) if rng.random() < 0.9 else bytes(12)
        return bytes(body)
    add_s2c(0x0645, gen_0645, 60)
    add_s2c(0x07D9, lambda: bytes(4) + rbytes(16), 10)
    add_s2c(0x07DC, lambda: rbytes(16) + bytes(4), 10)
    add_s2c(0x03F8, gen_03f8, 150)
    add_s2c(0x7535, lambda: b"\xb0\0\0\0" + rbytes(696), 3)
    add_s2c(0x0034, lambda: struct.pack("<II", 1, 1) if rng.random() < 0.7 else rbytes(8), 6)
    add_s2c(0x753A, lambda: b"\x03\x01\0\0" + rbytes(272), 4)
    add_s2c(0x3201, lambda: rng.choice([b"\x02\0\0\0" + rbytes(12), bytes(4), rbytes(4)]), 15)
    add_s2c(0x2F3C, lambda: bytes(4) + rbytes(12) + (bytes(36) if rng.random() < 0.8 else rbytes(36)), 10)
    add_s2c(0x2711, lambda: u32(1665) + u32(rng.choice([11, 12, 13])) + rbytes(12), 10)
    add_s2c(0x2715, lambda: rbytes(4) + text_field(22, rng.random() < 0.8) + rbytes(14), 30)

    def gen_1e7c():
        label = text_field(42, rng.random() < 0.85) if rng.random() < 0.9 else bytes(42)
        r = rng.random()
        if r < 0.4:
            stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(rng.randrange(0, 2_000_000_000))).encode()
            rest = stamp + rbytes(27)
        elif r < 0.7:
            rest = bytes(22) + rbytes(24)
        else:
            rest = rbytes(46)
        return label + rest
    add_s2c(0x1E7C, gen_1e7c, 60)
    add_s2c(0x061B, lambda: u16(rng.randrange(65536)) + (b"\xff\xff\x02\0\0\0" if rng.random() < 0.8 else rbytes(6)), 20)

    def gen_03f9():
        kind = rng.choice([0x42, 0x43, 0x44, 0x49])
        return struct.pack("<IHHB", rng.randrange(1 << 32), rng.randrange(2000), rng.randrange(2000), kind) + rbytes(
            rng.choice([0, 1, 11, 46, 60]))
    add_s2c(0x03F9, gen_03f9, 60)
    add_s2c(0x03FA, lambda: rbytes(4), 10)
    add_s2c(0x2787, lambda: rbytes(8), 10)

    def gen_2777():
        body = bytearray(struct.pack("<4I", 1, 1, 62, 0) + rbytes(66))
        body[50:58] = struct.pack("<II", rng.choice([item_id(), rng.randrange(1, 60000), 0]), rng.randrange(0, 12000))
        return bytes(body)
    add_s2c(0x2777, gen_2777, 30)
    add_s2c(0x3239, lambda: rbytes(12), 10)
    add_s2c(0x03F0, lambda: u32(rng.choice([14, 14, 3, rng.randrange(1 << 32)])), 10)
    for _ in range(25):
        body, _, _ = battle_entry_body(length=rng.choice([None, 5600]), even=rng.random() < 0.8)
        raw = s2c(0x03F0, body)
        add(raw, "S2C", 8000, None, "battle_entry")
        if rng.random() < 0.3:
            broken = bytearray(body)
            broken[98 + rng.randrange(40)] = 0x80
            add(s2c(0x03F0, bytes(broken)), "S2C", 8000, None, "battle_entry_broken")
    add_s2c(0x308C, lambda: b"" if rng.random() < 0.8 else rbytes(2), 5)
    add_s2c(0x32DF, lambda: struct.pack("<III", 0, 25, 0) if rng.random() < 0.8 else rbytes(12), 5)
    add_s2c(0x1772, lambda: rng.choice([struct.pack("<II", 2000, rng.randrange(0, 5000)), rbytes(8), rbytes(104)]), 20)
    for _ in range(40):
        body = battle_result_body(even=rng.random() < 0.8)
        add(s2c(0x0FA4, body), "S2C", 8000, None, "battle_result")
        add(s2c(0x0FA4, mutate(body)), "S2C", 8000, None, "battle_result_mutated")
    add_s2c(0x0FA4, lambda: bytes([1, rng.choice([7, 8, 10, 12, 9])]) + rbytes(rng.choice([363, 609, 700])), 10)
    for op in (0x0611, 0x0613, 0x05FE):
        add_s2c(op, lambda: bytes(4) if rng.random() < 0.8 else rbytes(4), 3)
    add_s2c(0x310D, lambda: rbytes(4), 5)
    # 오프라인 해석기로 넘어가는 opcode
    for _ in range(60):
        body = bytearray(rbytes(68))
        body[8:29] = text_field(21, rng.random() < 0.8)
        body[29:44] = text_field(15, rng.random() < 0.8)
        add(s2c(0x03FD, bytes(body)), "S2C", 8000, None, "entity_name")
    for _ in range(10):
        add(s2c(0x03FD, rbytes(rng.randrange(60, 75))), "S2C", 8000, None, "entity_name_len")
    add_s2c(0x044C, lambda: rbytes(4), 10)
    add_s2c(0x30B2, lambda: rbytes(8), 10)
    for op in (0x2713, 0x1F82):
        add_s2c(op, lambda: rbytes(rng.randrange(0, 80)), 3)
    for _ in range(150):
        op = rng.choice([rng.randrange(65536), rng.randrange(1 << 32)])
        add(s2c(op, rbytes(rng.randrange(0, 40))), "S2C", 8000, None, "s2c_random")
    # 헤더가 깨진 S2C (길이 불일치·raw[2]≠0·짧음)
    for _ in range(60):
        raw = s2c(rng.choice([0x1234, 0x03FD, 0x044C]), rbytes(rng.randrange(0, 70)),
                  length=rng.randrange(0, 90) if rng.random() < 0.5 else None)
        if rng.random() < 0.4:
            raw = raw[:2] + bytes([rng.randrange(1, 256)]) + raw[3:]
        add(raw, "S2C", 8000, None, "s2c_header")
    for n in range(0, 8):
        add(rbytes(n), "S2C", 8000, None, "s2c_short")

    # --- C2S 8000 분기
    for _ in range(60):
        view = bytearray(rbytes(20))
        r = rng.random()
        if r < 0.35:
            view[16:20] = bytes(4)
        elif r < 0.7:
            view[16:18] = rng.choice([bytes(2), rbytes(2)])
            view[18:20] = b"\xff\xff"
        add(c2s(bytes(view)), "C2S", 8000, None, "c2s_24")
    for code in list(core.SCREEN_REQUESTS) + [0x32CE, 0x753B, 0x7534, 0x1111]:
        for _ in range(2):
            view = u16(code) + (bytes(2) if rng.random() < 0.85 else rbytes(2))
            add(c2s(view), "C2S", 8000, None, "c2s_8")
    for code, values in ((0x0618, [0, 1, 2, 256]), (0x30B1, [0, 1, 2]), (0x2F27, [rng.randrange(1 << 32)]),
                         (0x2776, [0, 1]), (0x3001, [5]), (0x321E, [0x12345678]), (0x2FBB, [77]), (0x309E, [3]),
                         (0x328F, [9]), (0x0642, [0x1234, 0x10000]), (0x03FC, [0xABCDEF]), (0x0644, [0x22, 0x50000]),
                         (0x9999, [1])):
        for value in values:
            add(c2s(u16(code) + bytes(2) + u32(value)), "C2S", 8000, None, "c2s_12")
            add(c2s(u16(code) + rbytes(2) + u32(value)), "C2S", 8000, None, "c2s_12_mixed")
    for _ in range(40):
        kind = rng.randrange(5)
        if kind == 0:
            view = b"\xde\x30\0\0" + u32(rng.randrange(1 << 32)) + u32(rng.randrange(1 << 32))
            add(c2s(view, first=rng.choice([b"\x10\0", b"\x10\0", b"\x0f\0"])), "C2S", 8000, None, "c2s_30de")
        elif kind == 1:
            view = b"\x14\x27\0\0" + rbytes(4) + rng.choice([b"\x01\0", b"\x02\0", b"\x03\0"]) + rbytes(2)
            add(c2s(view), "C2S", 8000, None, "c2s_2714")
        elif kind == 2:
            view = b"\x0b\x31\0\0" + rbytes(2) + (b"RFTC" if rng.random() < 0.8 else b"RFTX") + rbytes(2)
            add(c2s(view), "C2S", 8000, None, "c2s_310b")
        elif kind == 3:
            view = b"\x06\x04\0\0" + u32(rng.randrange(1 << 32)) + rng.choice([bytes(4), b"\x01\0\0\0", rbytes(4)])
            add(c2s(view), "C2S", 8000, None, "c2s_0406")
        else:
            add(c2s(rbytes(12)), "C2S", 8000, None, "c2s_16_random")
    for _ in range(10):
        add(rbytes(20), "C2S", 8000, None, "c2s_20")
    for _ in range(40):
        k = rng.randrange(0, 4)
        view = bytearray(rbytes(68 + 44 * k))
        if rng.random() < 0.85:
            view[16:20] = bytes(4)
        for j in range(k + 1):
            if rng.random() < 0.6:
                base = 24 + 44 * j
                words = [rng.choice([5, 5, 4]), rng.choice([0x2043, 0x2043, 0x1111])] + [rng.randrange(1 << 32)
                                                                                        for _ in range(9)]
                view[base:base + 44] = struct.pack("<11I", *words)
        add(c2s(bytes(view)), "C2S", 8000, None, "c2s_records")
    for _ in range(40):
        add(rbytes(rng.randrange(0, 90)), "C2S", 8000, None, "c2s_random")

    # --- 4011
    for _ in range(40):
        name = korean(rng.randrange(0, 6)) if rng.random() < 0.8 else b"\x80\x41"
        raw = b"\0\0\x01\0" + rbytes(6) + u16(len(name) + 1) + name + b"\0"
        raw = u16(len(raw)) + raw[2:]
        if rng.random() < 0.15:
            raw = mutate(raw)
        add(raw, "C2S", 4011, None, "aux_start")
    for _ in range(120):
        raw = gen_speech(valid=rng.random() < 0.7)
        if rng.random() < 0.15:
            raw = mutate(raw)
        add(raw, "S2C", 4011, None, "speech")
    # 이름 길이가 이상한 말하기
    for _ in range(20):
        raw = bytes([0, 0, rng.choice([0x0E, 0x0C]), 0]) + rbytes(4) + u16(rng.randrange(0, 30)) + rbytes(rng.randrange(5, 25))
        add(raw, "S2C", 4011, None, "speech_bad_name")
    add(b"\x04\0\0\0", "C2S", 4011, None, "aux_keepalive")
    add(b"\x04\0\x04\0", "C2S", 4011, None, "aux_signal")
    for _ in range(30):
        raw = b"\x0a\0\x03\0" + struct.pack("<3H", map_index(), rng.randrange(500), rng.randrange(500))
        add(raw, "C2S", 4011, None, "aux_grid")
    for _ in range(40):
        add(rbytes(rng.randrange(0, 30)), rng.choice(["C2S", "S2C"]), 4011, None, "aux_random")
    for _ in range(20):
        add(rbytes(rng.randrange(0, 30)), rng.choice(["C2S", "S2C"]), rng.choice([1234, 4011, 8000]), None, "other_port")


# ---------------------------------------------------------------- MonitorDecoder 시나리오

SERVER = "211.233.83.84"
CLIENT = "192.168.0.10"


def scenario_messages(player=0x1234, map_idx=None, entry_name="본캐"):
    """한 게임 연결의 메시지 열: (시각 증가, 방향, 포트, raw)."""
    map_idx = map_idx if map_idx is not None else rng.choice(MAP_KEYS)
    name_bytes = entry_name.encode("cp949")
    detail_body = struct.pack("<IHHBB", (map_idx << 16) | player, 100, 200, 0x42, 3) + rbytes(50)
    monster_body = struct.pack("<IHHBB", (map_idx << 16) | 0x9001, 120, 210, 0x49, 7) + rbytes(15)
    entry_body, entry_fields, types = battle_entry_body(slots=10)
    slots = [i + 1 for i, code in enumerate(types) if code]
    before = [entry_fields[(slot - 1) * 27 + 2] // 2 for slot in slots]
    after = [value + rng.randrange(0, 5000) for value in before]
    result_body = battle_result_body(slots=10, values=after)
    result_body = result_body[:2] + detail_body + struct.pack("<IHHBB", (map_idx << 16) | 0x9002, 1, 2, 0x44, 9) + bytes(12) + result_body[2:]
    roster = struct.pack("<14H", player, *types, 0)
    flows = [
        (0.00, "S2C", 8000, s2c(0x753A, b"\x03\x01\0\0" + rbytes(272))),
        (0.05, "C2S", 8000, c2s(u16(0x753B) + bytes(2))),
        (0.20, "S2C", 8000, s2c(0x3201, b"\x02\0\0\0" + rbytes(12))),
        (0.30, "C2S", 4011, u16(12 + len(name_bytes) + 1) + b"\x01\0" + rbytes(6) + u16(len(name_bytes) + 1) + name_bytes + b"\0"),
        (0.40, "S2C", 8000, s2c(0x03FD, rbytes(4) + u32((map_idx << 16) | player) + (name_bytes + b"\0").ljust(21, b"\0")
                                 + "상단".encode("cp949").ljust(15, b"\0") + rbytes(24))),
        (0.50, "S2C", 8000, s2c(0x061B, u16(player) + b"\xff\xff\x02\0\0\0")),
        (0.60, "S2C", 8000, s2c(0x03F9, detail_body)),
        (0.61, "S2C", 8000, s2c(0x03F9, monster_body + rbytes(3))),
        (0.70, "S2C", 8000, s2c(0x03EE, bytes([2]) + uleb_encode(player) + uleb_encode(101) + uleb_encode(201) + b"\x01"
                                 + uleb_encode(0x9001) + uleb_encode(300) + uleb_encode(5) + b"\x00")),
        (0.80, "S2C", 8000, s2c(0x03F8, struct.pack("<4H", 1, 1, 1, 7) + u16(player) + monster_body + bytes(3) + rbytes(12))),
        (0.90, "S2C", 8000, s2c(0x0407, bytes(4) + rbytes(4) + bytes(4) + struct.pack("<HH", 1, 0) + rbytes(4)
                                 + detail_body + monster_body + bytes(7) + rbytes(30))),
        (1.00, "S2C", 8000, s2c(0x1772, struct.pack("<II", 2000, 2500))),
        (1.10, "S2C", 8000, s2c(0x0619, u16(player) + b"\x01\0")),
        (1.20, "S2C", 4011, gen_speech(True)),
        (1.30, "S2C", 8000, s2c(0x2713, rbytes(10))),
        (1.40, "C2S", 8000, c2s(bytes(16) + rbytes(4))),
        (1.41, "C2S", 8000, None),  # 24바이트 전투 요청(마스크 16~19 를 0 으로)
        (1.45, "S2C", 8000, s2c(0x3239, struct.pack("<III", 7, 8, 9))),
        (1.46, "S2C", 8000, s2c(0x03F0, u32(14))),
        (2.00, "C2S", 8000, None),
        (2.05, "S2C", 8000, s2c(0x044D, roster[:28])),
        (2.10, "S2C", 8000, s2c(0x03F0, entry_body)),
        (2.50, "C2S", 8000, c2s(bytes(16) + bytes(4) + u32(77) + struct.pack("<11I", 5, 0x2043, 1, 2, 3, 4, 5, 6, 7, 8, 9)
                                 + struct.pack("<11I", 5, 0x2043, 1, 2, 3, 9, 9, 9, 9, 8, 9))),
        (3.00, "S2C", 8000, s2c(0x308C, b"")),
        (3.10, "S2C", 8000, s2c(0x0FA4, result_body)),
        (3.20, "C2S", 8000, None),  # 복귀 요청(전투 표식)
        (3.30, "S2C", 8000, s2c(0x0FA4, battle_result_body(slots=12))),
        (3.40, "S2C", 8000, s2c(0x1234, b"\x80\x80")),
        (3.50, "S2C", 8000, s2c(0x0643, u16(5) + b"\x80" + bytes(10) + bytes(2) + b"\0" + b"ok\0")),
    ]
    marker = int.from_bytes(entry_body[4:6], "little")
    out = []
    for stamp, direction, port, raw in flows:
        if raw is None and stamp < 3:
            view = rbytes(16) + bytes([MASK[16], MASK[0], MASK[1], MASK[2]])  # 풀면 0
            raw = u16(24) + bytes([1]) + masked(view[:16]) + view[16:] + bytes([9])
        elif raw is None:
            suffix = bytes([(marker & 0xFF), marker >> 8, 0xFF, 0xFF])
            enc = bytes(s ^ MASK[(16 + i) % len(MASK)] for i, s in enumerate(suffix))
            raw = u16(24) + bytes([1]) + masked(rbytes(16)) + enc + bytes([9])
        out.append((stamp, direction, port, raw))
    return out


class Conn:
    def __init__(self, port, client_port, server=SERVER, client=CLIENT):
        self.port = port
        self.server = server
        self.client = client
        self.client_port = client_port
        self.isn = {"S2C": rng.randrange(1 << 32), "C2S": rng.randrange(1 << 32)}

    def ends(self, direction):
        if direction == "S2C":
            return self.server, self.port, self.client, self.client_port
        return self.client, self.client_port, self.server, self.port


def packetize(conns, messages, base_time, opts):
    """메시지 열을 TCP 세그먼트 열(dict)로 만든다. opts 로 섞기·중복·겹침·SYN 생략 등을 정한다."""
    streams = {}
    packets = []
    seqs = {}
    for conn in conns.values():
        for direction in ("C2S", "S2C"):
            src, sport, dst, dport = conn.ends(direction)
            seqs[(conn.port, direction)] = conn.isn[direction]
            if not opts.get("no_syn"):
                packets.append(dict(time=base_time, src=src, sport=sport, dst=dst, dport=dport,
                                    seq=conn.isn[direction], flags=0x02 if direction == "C2S" else 0x12, payload=b""))
            seqs[(conn.port, direction)] = (conn.isn[direction] + 1) & 0xFFFFFFFF
    for stamp, direction, port, raw in messages:
        conn = conns[port]
        src, sport, dst, dport = conn.ends(direction)
        key = (port, direction)
        pieces = [raw]
        if len(raw) > 3 and rng.random() < opts.get("split", 0.3):
            cut = rng.randrange(1, len(raw))
            pieces = [raw[:cut], raw[cut:]]
        for piece in pieces:
            packets.append(dict(time=base_time + stamp, src=src, sport=sport, dst=dst, dport=dport,
                                seq=seqs[key], flags=0x18, payload=piece))
            seqs[key] = (seqs[key] + len(piece)) & 0xFFFFFFFF
        streams.setdefault(key, []).append(len(packets) - 1)
    # 섞기: 같은 스트림의 이웃 세그먼트를 바꾼다
    for _ in range(int(len(packets) * opts.get("swap", 0.0))):
        i = rng.randrange(1, len(packets) - 1)
        packets[i], packets[i + 1] = packets[i + 1], packets[i]
    # 중복(재전송)
    for _ in range(int(len(packets) * opts.get("dup", 0.0))):
        i = rng.randrange(len(packets))
        packets.insert(rng.randrange(i, len(packets)), dict(packets[i]))
    # 겹침: 이전 세그먼트 끝과 다음 세그먼트 앞을 합친 재전송
    for _ in range(int(len(packets) * opts.get("overlap", 0.0))):
        i = rng.randrange(len(packets) - 1)
        a = packets[i]
        nxt = [p for p in packets[i + 1:] if (p["src"], p["sport"]) == (a["src"], a["sport"]) and p["payload"]]
        if a["payload"] and nxt:
            b = nxt[0]
            if (a["seq"] + len(a["payload"])) & 0xFFFFFFFF == b["seq"]:
                cut = rng.randrange(len(a["payload"]))
                merged = dict(b, seq=(a["seq"] + cut) & 0xFFFFFFFF, payload=a["payload"][cut:] + b["payload"])
                packets.insert(packets.index(b) + 1, merged)
    # 충돌: 같은 seq 에 다른 바이트(옵션)
    if opts.get("conflict"):
        data = [p for p in packets if p["payload"] and len(p["payload"]) > 2]
        p = rng.choice(data)
        packets.insert(packets.index(p) + 1, dict(p, payload=bytes(b ^ 0xFF for b in p["payload"])))
    # 누락: 세그먼트 하나를 뺀다(뒤는 pending 으로 남는다)
    if opts.get("drop"):
        data = [i for i, p in enumerate(packets) if p["payload"]]
        del packets[data[len(data) // 2]]
    return packets


def to_packet(entry, frame, capture="golden"):
    return Packet(capture, frame, entry["time"], entry["src"], entry["dst"], entry["sport"], entry["dport"],
                  entry.get("proto", "TCP"), entry["seq"], entry.get("ack", 0), entry["flags"], entry["payload"])


def run_scenario(name, packets, live=True, server=SERVER):
    records = []
    decoder = core.MonitorDecoder(server, "golden", records.append, live=live)
    serial = []
    for frame, entry in enumerate(packets, 1):
        packet = to_packet(entry, frame)
        decoder.feed(packet)
        serial.append(dict(frame=frame, time_s=entry["time"], src=entry["src"], dst=entry["dst"],
                           sport=entry["sport"], dport=entry["dport"], proto=entry.get("proto", "TCP"),
                           seq=entry["seq"], ack=entry.get("ack", 0), flags=entry["flags"],
                           payload=entry["payload"].hex()))
    decoder.finish()
    return {"name": name, "live": live, "server": server, "packets": serial,
            "records": json.loads(json.dumps(records, ensure_ascii=False))}


def build_monitor_cases():
    scenarios = []
    base = 1764000000.123456
    for index in range(14):
        game = Conn(8000, 50000 + index)
        aux = Conn(4011, 51000 + index)
        conns = {8000: game, 4011: aux}
        opts = dict(split=0.4)
        live = True
        server = SERVER
        name = f"scenario_{index}"
        if index in (1, 2, 3):
            opts.update(swap=0.15, dup=0.1, overlap=0.1)
            name += "_reorder"
        if index == 4:
            game.isn = {"S2C": (1 << 32) - 300, "C2S": (1 << 32) - 5}
            aux.isn = {"S2C": (1 << 32) - 1, "C2S": (1 << 32) - 2}
            opts.update(swap=0.1)
            name += "_seq_wrap"
        if index == 5:
            opts.update(conflict=True)
            name += "_conflict"
        if index == 6:
            opts.update(drop=True)
            name += "_drop"
        if index == 7:
            opts.update(no_syn=True)
            name += "_no_syn_live"
        if index == 8:
            opts.update(no_syn=True)
            live = False
            name += "_no_syn_offline"
        if index == 9:
            server = ""
            name += "_no_server_filter"
        if index == 10:
            live = False
            opts.update(swap=0.1, dup=0.1)
            name += "_offline"
        messages = scenario_messages(player=rng.randrange(1, 0x7FFF))
        packets = packetize(conns, messages, base + index * 100, opts)
        if index == 11:
            # RST 중간 + 새 SYN 재접속 + FIN
            cut = len(packets) // 2
            p = next(p for p in packets[cut:] if p["sport"] == 8000)
            packets.insert(packets.index(p) + 1, dict(p, flags=0x14, payload=b""))
            name += "_rst_reconnect"
            game2 = Conn(8000, 50000 + index)
            more = packetize({8000: game2, 4011: aux}, [m for m in scenario_messages() if m[2] == 8000][:12],
                             base + index * 100 + 50, dict(split=0.3))
            packets += more
            last = packets[-1]
            packets.append(dict(last, flags=0x11, payload=b"", seq=last["seq"]))
        if index == 12:
            # 다른 서버·UDP·양쪽 서버 포트 패킷은 무시된다. 헤더 불일치로 경계를 잃는 스트림.
            packets.insert(3, dict(packets[3], src="10.0.0.9"))
            packets.insert(4, dict(packets[4], proto="UDP"))
            packets.insert(5, dict(packets[5], sport=8000, dport=4011))
            g = next(p for p in packets if p["sport"] == 8000 and p["payload"])
            idx = packets.index(g)
            packets.insert(idx + 1, dict(g, seq=(g["seq"] + len(g["payload"])) & 0xFFFFFFFF, payload=b"\x09\x00\x05" + rbytes(6)))
            name += "_noise_bad_header"
        if index == 13:
            # pending 1024 초과
            g = next(p for p in packets if p["sport"] == 8000 and p["payload"])
            for k in range(1030):
                packets.append(dict(g, seq=(g["seq"] + 100000 + k * 10) & 0xFFFFFFFF, payload=rbytes(3), time=g["time"] + 9))
            name += "_pending_limit"
        scenarios.append(run_scenario(name, packets, live=live, server=server))
    # 두 게임 연결이 섞인 시나리오(다중 접속): 4011 이름은 진입 세션이 둘이라 잇지 않는다.
    conns_a = {8000: Conn(8000, 60001), 4011: Conn(4011, 61001)}
    conns_b = {8000: Conn(8000, 60002), 4011: Conn(4011, 61002)}
    packets = packetize(conns_a, scenario_messages(), base + 5000, dict(split=0.3))
    packets += packetize(conns_b, scenario_messages(), base + 5000.05, dict(split=0.3))
    packets.sort(key=lambda p: p["time"])
    scenarios.append(run_scenario("two_connections", packets))
    return scenarios


# ---------------------------------------------------------------- pcapng

def pcapng_bytes(packets):
    def block(btype, body, endian="<"):
        pad = (-len(body)) % 4
        length = 12 + len(body) + pad
        return struct.pack(endian + "II", btype, length) + body + bytes(pad) + struct.pack(endian + "I", length)

    def shb(endian):
        return block(0x0A0D0D0A, struct.pack(endian + "IHHq", 0x1A2B3C4D, 1, 0, -1), endian)

    def idb(endian, linktype, tsresol=None):
        options = b""
        if tsresol is not None:
            options = struct.pack(endian + "HH", 9, 1) + bytes([tsresol]) + bytes(3) + struct.pack(endian + "HH", 0, 0)
        return block(1, struct.pack(endian + "HHI", linktype, 0, 65535) + options, endian)

    def frame(entry, vlan=False, fragment=False):
        payload = entry["payload"]
        if entry.get("proto", "TCP") == "TCP":
            l4 = struct.pack("!HHIIBBHHH", entry["sport"], entry["dport"], entry["seq"], entry.get("ack", 0),
                             5 << 4, entry["flags"], 65535, 0, 0) + payload
            proto = 6
        else:
            l4 = struct.pack("!HHHH", entry["sport"], entry["dport"], 8 + len(payload), 0) + payload
            proto = 17
        ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(l4), 0, 0x2000 if not fragment else 0x0005, 64, proto, 0,
                         bytes(int(v) for v in entry["src"].split(".")), bytes(int(v) for v in entry["dst"].split(".")))
        eth = bytes(6) + bytes(6) + ((b"\x81\x00" + b"\x00\x01") if vlan else b"") + b"\x08\x00"
        return eth + ip + l4

    def epb(endian, iface, ticks, data):
        return block(6, struct.pack(endian + "IIIII", iface, ticks >> 32, ticks & 0xFFFFFFFF, len(data), len(data)) + data,
                     endian)

    out = shb("<") + idb("<", 1) + idb("<", 1, 9) + idb("<", 101)
    for i, entry in enumerate(packets):
        iface = 1 if i % 3 == 1 else 0
        ticks = int(round(entry["time"] * (1e9 if iface == 1 else 1e6)))
        out += epb("<", iface, ticks, frame(entry, vlan=i % 5 == 2))
        if i == 4:
            out += epb("<", 2, ticks, b"raw-not-ethernet")
            out += epb("<", 0, ticks, frame(dict(entry, proto="UDP"), fragment=False))
            out += epb("<", 0, ticks, frame(entry, fragment=True))
    # 두 번째 섹션은 빅 엔디언
    out += shb(">") + idb(">", 1)
    for entry in packets[-5:]:
        out += epb(">", 0, int(round(entry["time"] * 1e6)), frame(entry))
    return out


def build_pcapng():
    game = Conn(8000, 52000)
    aux = Conn(4011, 52001)
    packets = packetize({8000: game, 4011: aux}, scenario_messages(), 1764000500.5, dict(split=0.3, swap=0.05))
    data = pcapng_bytes(packets)
    path = OUT / "capture.pcapng"
    path.write_bytes(data)
    parsed = read_pcapng(path)
    serial = [dict(capture=p.capture, frame=p.frame, time_s=p.time_s, src=p.src, dst=p.dst, sport=p.sport,
                   dport=p.dport, proto=p.proto, seq=p.seq, ack=p.ack, flags=p.flags, payload=p.payload.hex())
              for p in parsed]
    records = []
    decoder = core.MonitorDecoder("", path.stem, records.append, live=False)
    for p in parsed:
        decoder.feed(p)
    decoder.finish()
    return serial, records


def write_jsonl(path, rows):
    with path.open("w", encoding="utf-8") as f:
        for row in rows:
            f.write(json.dumps(row, ensure_ascii=False) + "\n")


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    build_decode_cases()
    write_jsonl(OUT / "decode_cases.jsonl", cases)
    write_jsonl(OUT / "monitor_cases.jsonl", build_monitor_cases())
    serial, records = build_pcapng()
    write_jsonl(OUT / "pcapng_packets.jsonl", serial)
    write_jsonl(OUT / "pcapng_records.jsonl", records)
    errors = {}
    for case in cases:
        if "error" in case:
            key = case["error"]["type"]
            errors[key] = errors.get(key, 0) + 1
    kinds = {}
    for case in cases:
        if case.get("result"):
            kinds[case["result"]["kind"]] = kinds.get(case["result"]["kind"], 0) + 1
    print(f"decode cases {len(cases)}, errors {errors}, kinds {len(kinds)}")
    print(sorted(kinds.items()))


if __name__ == "__main__":
    main()
