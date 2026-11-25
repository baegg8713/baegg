"""Packet capture, TCP framing and decoding for the local monitor."""
import ipaddress
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
from collections import OrderedDict
from dataclasses import dataclass, field
from datetime import datetime
from functools import lru_cache
from pathlib import Path

from gersang_pcap_offline_decoder import Packet, decode_message, read_pcapng, uleb

PORTS = {8000, 4011}
IGNORED_OPCODES = {0x2713, 0x1F82}
SHORT_CLIENT_MASK = b"gerAksang54876321"
MONSTER_TYPE_CANDIDATES = frozenset((0x44, 0x48, 0x49, 0x4A, 0x4D))
SCREEN_REQUESTS = {
    0x2FDE: "인벤토리", 0x2FDC: "공유물품 주막", 0x2FEF: "공유물품 주막",
    0x31AA: "정령 보관소", 0x3007: "옷장", 0x0B5B: "아이템 받기",
    0x326A: "상단 정보", 0x3257: "상단 정보", 0x32A2: "상단 토벌",
    0x32C1: "상단 연구", 0x32A9: "상단 상점", 0x327A: "상단 창고",
    0x3067: "거대 보스", 0x2FC6: "육의전", 0x3055: "육의전",
    0x32E4: "육의전 물품 등록", 0x30A0: "정령 포획 시도",
    0x328B: "시간은 금", 0x05E0: "보유 재산", 0x05E2: "보유 재산",
}
SCREEN_RESPONSES = {
    (0x2FDF, 211): "인벤토리", (0x2FDD, 208): "공유물품 주막",
    (0x31AB, 16): "정령 보관소", (0x3008, 804): "옷장",
    (0x326B, 1486): "상단 정보", (0x3258, 276): "상단 정보",
    (0x32A3, 880): "상단 토벌", (0x32C2, 68): "상단 연구",
    (0x32AA, 1524): "상단 상점", (0x3068, 8): "거대 보스",
    (0x2FC7, 36): "육의전", (0x3056, 36): "육의전",
    (0x32E5, 4): "육의전 물품 등록", (0x30A1, 4): "정령 포획 시도",
    (0x05E1, 32): "보유 재산", (0x05E3, 4): "보유 재산",
}
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


@lru_cache(maxsize=1)
def game_lookup():
    path = Path(__file__).with_name("gersang_lookup.json")
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def related_portals(x, y):
    index = game_lookup()
    matches = []
    for portal in index.get("portals", ()):
        start_map, sx, sy = portal["start"]
        dest_map, dx, dy = portal["destination"]
        if (x, y) not in ((sx, sy), (dx, dy)):
            continue
        maps = index.get("maps", {})
        matches.append(dict(portal, start_map_name=maps.get(str(start_map), {}).get("name"),
                            destination_map_name=maps.get(str(dest_map), {}).get("name")))
    return matches


def local_time(epoch):
    return datetime.fromtimestamp(epoch).astimezone().isoformat(timespec="milliseconds")


def tshark_path():
    path = shutil.which("tshark")
    if path:
        return path
    path = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Wireshark" / "tshark.exe"
    if path.is_file():
        return str(path)
    raise RuntimeError("TShark를 찾을 수 없습니다. TShark 설치 및 실행 경로(PATH)를 확인하세요.")


def interfaces():
    try:
        result = subprocess.run([tshark_path(), "-D"], creationflags=NO_WINDOW,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                timeout=20)
    except subprocess.TimeoutExpired as error:
        raise RuntimeError("어댑터 목록 조회가 20초 안에 끝나지 않았습니다.") from error
    detail = result.stderr.decode("utf-8", errors="replace").strip()
    if result.returncode:
        raise RuntimeError(f"어댑터 목록 조회 실패: {detail or f'TShark 종료 코드 {result.returncode}'}")
    found = [line for line in result.stdout.decode("utf-8", errors="replace").splitlines()
             if re.match(r"\d+\. ", line) and (os.name != "nt" or "NPF_" in line)]
    if not found:
        hint = "Npcap 설치 상태" if os.name == "nt" else "dumpcap 설치 상태와 캡처 권한"
        raise RuntimeError(f"캡처 어댑터가 없습니다. {hint}을 확인하세요."
                           + (f" · {detail}" if detail else ""))
    return found


def capture_packets(interface, server, control):
    capture_filter = "ip and tcp and (port 8000 or port 4011)"
    if server:
        capture_filter += f" and host {ipaddress.IPv4Address(server)}"
    fields = ("frame.number", "frame.time_epoch", "ip.src", "ip.dst",
              "tcp.srcport", "tcp.dstport", "tcp.seq_raw", "tcp.ack_raw",
              "tcp.flags", "tcp.payload")
    command = [tshark_path(), "-i", interface, "-n", "-p", "-l",
               "-f", capture_filter,
               "-T", "fields", "-E", "occurrence=f"]
    for name in fields:
        command.extend(("-e", name))
    with tempfile.TemporaryFile() as errors:
        proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=errors,
                                text=True, encoding="utf-8", errors="replace",
                                creationflags=NO_WINDOW)
        control.attach(proc)
        try:
            with proc.stdout:
                for line in proc.stdout:
                    values = line.rstrip("\r\n").split("\t")
                    if len(values) != len(fields) or not all(values[:9]):
                        continue
                    frame, stamp, src, dst, sport, dport, seq, ack, flags, raw = values
                    yield Packet("live", int(frame), float(stamp), src, dst, int(sport),
                                 int(dport), "TCP", int(seq), int(ack), int(flags, 16),
                                 bytes.fromhex(raw.replace(":", "")))
            status = proc.wait()
            if status and not control.stopped.is_set():
                errors.seek(0)
                raise RuntimeError(errors.read().decode("utf-8", "replace").strip()
                                   or f"TShark 종료 코드 {status}")
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait()


def strict_text(raw):
    return raw.split(b"\0", 1)[0].decode("cp949")


def read_varuint64_fields(body, offset, count):
    values = []
    for _ in range(count):
        start, value = offset, 0
        for shift in range(0, 70, 7):
            if offset >= len(body):
                raise ValueError("가변 길이 정수 잘림")
            byte = body[offset]
            offset += 1
            value |= (byte & 127) << shift
            if byte < 128:
                if value > 0xFFFFFFFFFFFFFFFF or (offset - start > 1 and byte == 0):
                    raise ValueError("가변 길이 정수 범위 또는 형식 불일치")
                values.append(value)
                break
        else:
            raise ValueError("가변 길이 정수 한도 초과")
    return values, offset


def experience_fields(body, result):
    try:
        if result["kind"] == "battle_entry_candidate" and result.get("occupied_slots_candidate") in (10, 12):
            fields, _ = read_varuint64_fields(body, 98, 12 * 27)
            slots = [index for index, code in enumerate(result["types_raw"], 1) if code]
            raw = [fields[(slot - 1) * 27 + 2] for slot in slots]
        elif result["kind"] == "battle_result_snapshot_candidate" and result["roster_slots_candidate"] in (10, 12):
            slots = None
            count = 34 + (result["roster_slots_candidate"] - 1) * 16
            ends = [i for i, byte in enumerate(body) if byte < 128]
            if len(ends) <= count or ends[-1] != len(body) - 1:
                return
            fields, end = read_varuint64_fields(body, ends[-count-1] + 1, count)
            if end != len(body):
                return
            raw = [fields[2], *fields[36::16]]
        else:
            return
    except ValueError:
        return
    expected = result.get("occupied_slots_candidate", result.get("roster_slots_candidate"))
    if len(raw) == expected and all(value % 2 == 0 for value in raw):
        result["experience_by_slot"] = [value // 2 for value in raw]
        if slots is not None:
            result["experience_slots"] = slots


def track_battle_experience(active, session, decoded):
    kind = decoded["kind"]
    if kind == "battle_entry_candidate":
        active.pop(session, None)
        if "experience_by_slot" in decoded:
            active[session] = (decoded["battle_marker"], decoded["experience_by_slot"],
                               decoded["experience_slots"])
    elif kind == "battle_result_snapshot_candidate":
        before = active.pop(session, None)
        after = decoded.get("experience_by_slot")
        if before and after and len(before[1]) == len(after):
            gains = [end - start for start, end in zip(before[1], after)]
            if all(value >= 0 for value in gains):
                decoded.update(experience_gains=gains, experience_total=sum(gains),
                               experience_battle_marker=before[0], experience_slots=before[2])
            else:
                decoded["experience_comparison"] = "decrease_observed"
    elif kind in ("character_selection_candidate", "map_transition_candidate"):
        active.pop(session, None)


class PlayerIdentity:
    """Match an auxiliary login name to a recent game entry and object name."""

    def __init__(self):
        self.entries = {}
        self.names = {}

    def observe(self, session, direction, peers, stamp, decoded):
        kind = decoded["kind"]
        if direction == "S2C" and kind == "character_selection_candidate":
            self.names.pop(session, None)
            self.entries.get(peers, {}).pop(session, None)
        elif direction == "S2C" and kind == "game_entry_candidate":
            entries = self.entries.setdefault(peers, {})
            for key, seen in list(entries.items()):
                if stamp - seen > 5:
                    del entries[key]
            entries[session] = stamp
        elif direction == "C2S" and kind == "aux_character_start_candidate":
            entries = self.entries.get(peers, {})
            recent = [key for key, seen in entries.items() if 0 <= stamp - seen <= 5]
            if len(recent) == 1 and decoded["name"]:
                self.names[recent[0]] = decoded["name"]
                del entries[recent[0]]
        elif direction == "S2C" and kind == "entity_name_or_metadata":
            name = self.names.get(session)
            ident = decoded["id_low16"]
            if name and decoded["name_cp949"] == name and 0 < ident < 0x8000:
                decoded["player_id_by_name"] = ident


class PacketEvidence:
    """Cross-check fields against previously received messages on one connection."""

    def __init__(self):
        self.objects = OrderedDict()
        self.roster = None
        self.battle = None
        self.attack_patterns = set()
        self.counting_attacks = False
        self.last_battle_request = None
        self.event_candidate = None
        self.battle_state = None
        self.last_battle_rejection = None

    def observe_server(self, raw, decoded, stamp, seq=None):
        kind = decoded["kind"]
        body = raw[7:]
        event = self.event_candidate
        self.event_candidate = None
        if kind == "field_event_packet_candidate" and self.last_battle_request is not None and seq is not None:
            elapsed = stamp - self.last_battle_request
            if 0 <= elapsed <= 0.1:
                request_delay_ms = round(elapsed * 1000, 1)
                decoded["battle_request_delay_ms"] = request_delay_ms
                decoded["battle_state"] = "event_pending"
                self.battle_state = "event_pending"
                self.event_candidate = (
                    stamp,
                    (seq + len(raw)) & 0xFFFFFFFF,
                    request_delay_ms,
                    tuple(decoded.get("values_raw", ())),
                )
                self.last_battle_request = None
        elif (kind == "short_battle_response" and decoded["code_raw"] == 14
              and event and seq == event[1] and 0 <= stamp - event[0] <= 0.1):
            response_delay_ms = round((stamp - event[0]) * 1000, 1)
            decoded.update(
                kind="battle_rejection_response",
                battle_state="rejected",
                rejection_reason_candidate="field_event_0x3239",
                event_opcode="0x3239",
                event_values_raw=list(event[3]),
                battle_request_to_event_ms=event[2],
                event_to_response_ms=response_delay_ms,
            )
            self.battle_state = "rejected"
            self.last_battle_rejection = {
                "time": stamp,
                "response_code": decoded["code_raw"],
                "event_values_raw": list(event[3]),
                "battle_request_to_event_ms": event[2],
                "event_to_response_ms": response_delay_ms,
            }
            self.battle = None
            self.counting_attacks = False
            self.last_battle_request = None
        if kind == "character_selection_candidate":
            self.objects.clear()
            self.roster = self.battle = None
            self.attack_patterns.clear()
            self.counting_attacks = False
            self.last_battle_request = None
        elif kind == "entity_detail_candidate" and len(body) >= 20:
            key = body[:9]
            samples = self.objects.setdefault(key, [])
            if body not in samples:
                samples.insert(0, body)
                del samples[4:]
            self.objects.move_to_end(key)
            if len(self.objects) > 4096:
                self.objects.popitem(last=False)
        elif kind == "battle_roster_candidate":
            self.roster = (stamp, body[2:26])
        elif kind == "battle_entry_candidate":
            self.battle = (stamp, decoded["battle_marker"])
            self.battle_state = "in_battle"
            decoded["battle_state"] = self.battle_state
            self.last_battle_request = None
            self.attack_patterns.clear()
            self.counting_attacks = True
            if self.roster and 0 <= stamp - self.roster[0] <= 20:
                decoded["roster_bytes_match"] = body[62:86] == self.roster[1]
            self.roster = None
        elif kind in ("battle_end_candidate", "battle_end_notice_candidate",
                      "battle_result_snapshot_candidate"):
            if kind in ("battle_end_candidate", "battle_end_notice_candidate"):
                self.battle_state = "ended"
                decoded["battle_state"] = self.battle_state
            if self.attack_patterns:
                decoded["estimated_kills"] = len(self.attack_patterns)
            self.counting_attacks = False
            if kind == "battle_result_snapshot_candidate":
                self.attack_patterns.clear()

        if kind in ("entity_container_candidate", "map_transition_candidate",
                    "battle_result_snapshot_candidate") and self.objects:
            embedded = self.find_embedded(body)
            if embedded:
                decoded["embedded_entities"] = embedded
                if kind in ("map_transition_candidate", "battle_result_snapshot_candidate"):
                    nearby = self.adjacent_compact_entities(body, embedded)
                    if nearby:
                        decoded["compact_entities"] = nearby
        if kind == "map_transition_candidate":
            self.roster = self.battle = None
            self.attack_patterns.clear()
            self.counting_attacks = False

    def find_embedded(self, body):
        offset = 0
        records = []
        while offset <= len(body) - 20:
            samples = self.objects.get(body[offset:offset+9], ())
            match = max((sample for sample in samples if body.startswith(sample, offset)),
                        key=len, default=None)
            if match is None:
                offset += 1
                continue
            ident, x, y, code = struct.unpack_from("<IHHB", match)
            records.append(dict(body_offset=offset, length=len(match), entity_id=ident,
                                x_candidate=x, y_candidate=y, type_raw=code, subtype_raw=match[9]))
            offset += len(match)
        return records

    @staticmethod
    def adjacent_compact_entities(body, embedded):
        records = {}
        occupied = [(entry["body_offset"], entry["body_offset"] + entry["length"])
                    for entry in embedded]
        for anchor in embedded:
            map_index = anchor["entity_id"] >> 16
            for step, start in ((-22, anchor["body_offset"] - 22),
                                (22, anchor["body_offset"] + anchor["length"])):
                offset = start
                while 0 <= offset <= len(body) - 22:
                    if any(offset < end and offset + 22 > begin for begin, end in occupied):
                        break
                    ident, x, y, code = struct.unpack_from("<IHHB", body, offset)
                    if (not ident or ident >> 16 != map_index or code not in MONSTER_TYPE_CANDIDATES
                            or any(body[offset+15:offset+22])):
                        break
                    records[offset] = dict(body_offset=offset, length=22, entity_id=ident,
                                           x_candidate=x, y_candidate=y, type_raw=code,
                                           subtype_raw=body[offset+9])
                    offset += step
        return [records[offset] for offset in sorted(records)]

    def observe_client(self, decoded, stamp):
        if decoded["kind"] == "battle_start_request_candidate":
            self.last_battle_request = stamp
            self.battle_state = "pending"
            self.last_battle_rejection = None
            decoded["battle_state"] = self.battle_state
        if self.counting_attacks and decoded["kind"] == "client_battle_records_candidate":
            previous_count = len(self.attack_patterns)
            found = False
            for record in decoded["records"]:
                if record.get("attack_report_candidate"):
                    found = True
                    self.attack_patterns.add(tuple(record["words_raw"][4:8]))
            if found:
                decoded["estimated_kills"] = len(self.attack_patterns)
                decoded["estimated_kills_added"] = len(self.attack_patterns) - previous_count
        if decoded["kind"] == "battle_return_request_candidate" and self.battle:
            entered, marker = self.battle
            if 0 <= stamp - entered <= 900:
                decoded["battle_marker_match"] = decoded["battle_marker"] == marker
                if decoded["battle_marker_match"]:
                    self.battle = None


def position_updates(body):
    if not body:
        raise ValueError("03EE 객체 개수 누락")
    offset = 1
    updates = []
    for _ in range(body[0]):
        values = []
        for _ in range(3):
            value, end = uleb(body, offset)
            if value > 0xFFFFFFFF or (end - offset > 1 and body[end - 1] == 0):
                raise ValueError("03EE 가변 길이 정수 형식 불일치")
            values.append(value)
            offset = end
        if offset >= len(body):
            raise ValueError("03EE 레코드 끝 바이트 누락")
        ident, x, y = values
        updates.append(dict(entity_id=ident, x_candidate=x, y_candidate=y,
                            extra_byte=body[offset]))
        offset += 1
    if offset != len(body):
        raise ValueError("03EE 본문 길이 불일치")
    return dict(kind="entity_position_updates", count=len(updates),
                updates=updates, complete=False)


def decode(raw, direction, port, player_id=None):
    if (direction == "C2S" and port == 4011 and len(raw) >= 14
            and raw[2:4] == b"\x01\0" and raw[-1] == 0
            and int.from_bytes(raw[10:12], "little") == len(raw) - 12):
        return None, dict(kind="aux_character_start_candidate", name=strict_text(raw[12:]),
                          complete=False)
    if direction == "S2C" and port == 4011 and len(raw) >= 15 and raw[2:4] in (b"\x0e\0", b"\x0c\0"):
        repeating = raw[2] == 0x0E
        sender_id, name_length = struct.unpack_from("<IH", raw, 4)
        end = 10 + name_length
        if name_length < 2 or end + 4 > len(raw) or raw[end - 1] != 0:
            raise ValueError("반복 말하기 이름 길이 불일치")
        text_length = int.from_bytes(raw[end:end+2], "little")
        text = raw[end+2:]
        if text_length != len(text) or (repeating and text[0] != 0x30) or text[-1] != 0:
            raise ValueError("말하기 본문 형식 불일치")
        return None, dict(kind="repeat_speech" if repeating else "local_speech", sender_id_raw=sender_id,
                          sender=strict_text(raw[10:end]), text=strict_text(text[int(repeating):]),
                          complete=False)
    if direction == "C2S" and port == 4011 and raw == b"\x04\x00\x00\x00":
        return None, None
    if direction == "C2S" and port == 4011 and raw == b"\x04\x00\x04\x00":
        return None, dict(kind="battle_field_signal_candidate", code_raw=4, complete=False)
    if (direction == "C2S" and port == 4011 and len(raw) == 10
            and raw[:4] == b"\x0a\0\x03\0"):
        map_index, grid_x, grid_y = struct.unpack_from("<3H", raw, 4)
        map_info = game_lookup().get("maps", {}).get(str(map_index))
        if map_info:
            return None, dict(kind="movement_grid_candidate", map_index=map_index,
                              map_name=map_info["name"], grid_x=grid_x, grid_y=grid_y,
                              complete=False)
    if direction == "C2S" and port == 8000:
        if len(raw) == 24:
            suffix = bytes(raw[i+3] ^ SHORT_CLIENT_MASK[i % len(SHORT_CLIENT_MASK)]
                           for i in range(16, 20))
            if suffix == b"\0" * 4:
                return None, dict(kind="battle_start_request_candidate", complete=False)
            if suffix[2:] == b"\xff\xff" and any(suffix[:2]):
                return None, dict(kind="battle_return_request_candidate",
                                  battle_marker=int.from_bytes(suffix[:2], "little"), complete=False)
        if len(raw) in (8, 12, 16):
            view = bytes(a ^ b for a, b in zip(raw[3:-1], SHORT_CLIENT_MASK))
            if len(raw) == 8 and view[2:] == b"\0\0":
                code = int.from_bytes(view[:2], "little")
                if code in SCREEN_REQUESTS:
                    return None, dict(kind="screen_request_candidate", screen=SCREEN_REQUESTS[code],
                                      opcode_raw=code, complete=False)
                if code == 0x32CE:
                    return None, dict(kind="battle_return_followup_candidate", complete=False)
            if len(raw) == 12 and view[2:4] == b"\0\0":
                code = int.from_bytes(view[:2], "little")
                value = int.from_bytes(view[4:], "little")
                if code == 0x0618 and view[4] in (0, 1):
                    return None, dict(kind="combat_mode_request_candidate", combat=bool(view[4]),
                                      complete=False)
                if code == 0x30B1 and value in (0, 1):
                    return None, dict(kind="satiety_shortcut_candidate", shortcut=value + 1,
                                      complete=False)
                if code == 0x2F27:
                    return None, dict(kind="dice_request_candidate", value_raw=value, complete=False)
                if code == 0x2776 and value == 0:
                    return None, dict(kind="battle_field_signal_candidate", code_raw=code, complete=False)
                queries = {0x3001: ("거상 상점", "항목"), 0x321E: ("육의전 물품 목록", "페이지"),
                           0x2FBB: ("NPC 상호작용", "객체 ID"), 0x309E: ("정령 탐색", "탐색 코드"),
                           0x328F: ("시간은 금 이동", "목록 번호")}
                if code in queries:
                    screen, label = queries[code]
                    if code == 0x321E:
                        value &= 0xFFFF
                    return None, dict(kind="screen_query_candidate", screen=screen, label=label,
                                      value_candidate=value, opcode_raw=code, complete=False)
            if len(raw) == 12 and view[:4] == b"\x42\x06\0\0" and view[6:] == b"\0\0":
                return None, dict(kind="tooltip_request", entry_id=int.from_bytes(view[4:6], "little"),
                                  complete=False)
            if len(raw) == 16 and raw[:2] == b"\x10\0" and view[:4] == b"\xde\x30\0\0":
                return None, dict(kind="battle_rejection_notice_candidate", opcode_raw=0x30DE,
                                  values_raw=struct.unpack_from("<II", view, 4), complete=False)
            if (len(raw) == 16 and view[:4] == b"\x14\x27\0\0"
                    and view[8:10] in (b"\x01\0", b"\x02\0")):
                return None, None
            if len(raw) == 16 and view[:4] == b"\x0b\x31\0\0" and view[6:10] == b"RFTC":
                return None, dict(kind="skill_preset_request_candidate", complete=False)
            if len(raw) == 12 and view[:4] == b"\xfc\x03\0\0":
                return None, dict(kind="entity_lookup_candidate",
                                  entity_id=int.from_bytes(view[4:], "little"), complete=False)
            if len(raw) == 12 and view[:4] == b"\x44\x06\0\0" and view[6:] == b"\0\0":
                return None, dict(kind="field_info_request", entry_id=int.from_bytes(view[4:6], "little"),
                                  complete=False)
            if len(raw) == 16 and view[:4] == b"\x06\x04\0\0" and view[8:] in (b"\0" * 4, b"\x01\0\0\0"):
                return None, dict(kind="map_transition_request", destination_code_raw=int.from_bytes(
                    view[4:8], "little"), mode_raw=view[8], complete=False)
            if len(raw) == 8 and view in (b"\x3b\x75\0\0", b"\x34\x75\0\0"):
                return None, dict(kind="login_short_request_candidate",
                                  opcode_raw=int.from_bytes(view, "little"), complete=False)
        if len(raw) == 20:
            return None, dict(kind="client_movement_candidate", complete=False)
        if len(raw) >= 72 and (len(raw) - 72) % 44 == 0:
            view = bytes(value ^ SHORT_CLIENT_MASK[i % len(SHORT_CLIENT_MASK)]
                         for i, value in enumerate(raw[3:-1]))
            if view[16:20] == b"\0" * 4:
                tick = int.from_bytes(view[20:24], "little")
                records = [dict(type_raw=words[1], words_raw=words)
                           for words in struct.iter_unpack("<11I", view[24:])]
                for record in records:
                    words = record["words_raw"]
                    if record["type_raw"] == 0x2043 and words[0] == 5:
                        record.update(attack_report_candidate=True,
                                      normalized_words=[words[4] ^ words[i] for i in (5, 6, 7)])
                return None, dict(kind="client_battle_records_candidate", tick_raw=tick,
                                  records=records, complete=False)
    if direction != "S2C" or port != 8000:
        return None, {"kind": "unknown", "complete": False}
    opcode = int.from_bytes(raw[3:7], "little")
    body = raw[7:]
    if opcode in IGNORED_OPCODES:
        return opcode, None
    if opcode == 0x03EE:
        result = position_updates(body)
    elif opcode == 0x2F28 and len(body) == 4 and body[:2] == b"\0\0":
        result = dict(kind="dice_result_candidate", value=int.from_bytes(body[2:], "little"),
                      complete=False)
    elif opcode == 0x1BAE and len(body) == 28 and body[:4] == b"\x01\0\0\0":
        _, armor, code, amount, reward, quantity = struct.unpack("<IIIQII", body)
        names = game_lookup().get("items", {})
        result = dict(kind="experience_exchange_candidate", experience_amount=amount,
                      armor_id=armor, armor_name=names.get(str(armor)), code_raw=code,
                      reward_raw=reward, reward_name_candidate=names.get(str(reward & 0xFFFF)),
                      quantity_candidate=quantity, complete=False)
    elif opcode == 0x0619 and len(body) == 4 and body[2:] in (b"\0\0", b"\x01\0"):
        entity, mode = struct.unpack("<HH", body)
        result = dict(kind="combat_mode", entity_id=entity, combat=bool(mode), complete=True)
    elif opcode in (0x0622, 0x0623) and len(body) == 4:
        ident, detail = struct.unpack("<HH", body)
        result = dict(kind="battle_wait_signal_candidate" if opcode == 0x0622
                      else "entity_status_signal_candidate", entity_id=ident,
                      detail_raw=detail, complete=False)
    elif opcode == 0x328C and len(body) >= 4 and body[0] == 0 and body[2:4] == b"\0\0":
        count = body[1]
        if 4 + count * 16 != len(body):
            raise ValueError("시간은 금 목적지 목록 길이 불일치")
        maps = game_lookup().get("maps", {})
        destinations = [dict(slot=slot, map_index=index, map_name=maps.get(str(index), {}).get("name"),
                             x_candidate=x, y_candidate=y, extra_raw=extra)
                        for slot, index, extra, x, y in struct.iter_unpack("<HHIII", body[4:])]
        result = dict(kind="timed_destinations_candidate", destinations=destinations, complete=False)
    elif opcode == 0x0709 and len(body) >= 20 and body[:4] == b"\0" * 4:
        index, x, y = struct.unpack_from("<HHH", body, 4)
        map_info = game_lookup().get("maps", {}).get(str(index))
        result = dict(kind="unknown", complete=False)
        if map_info:
            result.update(kind="map_transition_candidate", map_index_candidate=index,
                          map_name_candidate=map_info["name"], x_candidate=x, y_candidate=y,
                          transition_source="timed_destination")
    elif opcode == 0x0643 and len(body) >= 16 and body[15] == 0:
        result = dict(kind="tooltip_response", entry_id=int.from_bytes(body[:2], "little"),
                      title=strict_text(body[2:13]), text=strict_text(body[16:]),
                      tag_raw=int.from_bytes(body[13:15], "little"), complete=False)
    elif opcode == 0x30FA and len(body) == 20:
        prefix, actor, a, b, state = struct.unpack("<5I", body)
        result = (dict(kind="mount_state_candidate", entity_id=actor, mounted=bool(state), complete=False)
                  if prefix == 0 and a == b == 15 and state in (0, 1)
                  else dict(kind="unknown", complete=False))
    elif opcode == 0x03FE and len(body) == 12:
        x, y, item_id, quantity = struct.unpack("<HHII", body)
        result = dict(kind="field_item_drop_candidate", x=x, y=y, item_id_raw=item_id,
                      quantity_candidate=quantity, complete=False)
        name = game_lookup().get("items", {}).get(str(item_id))
        if name:
            result["item_name_candidate"] = name
    elif opcode == 0x044D and len(body) == 28:
        entity, *types, tail = struct.unpack("<14H", body)
        result = dict(kind="battle_roster_candidate", entity_id=entity,
                      types_raw=types, occupied_slots_candidate=sum(bool(code) for code in types),
                      tail_raw=tail, complete=False)
    elif opcode == 0x044E and len(body) >= 12 and len(body) % 4 == 0:
        count, *values = struct.unpack(f"<{len(body)//4}I", body)
        if 0 < count < len(values) and not any(values[count:-1]):
            result = dict(kind="battle_participants_candidate", types_raw=values[:count],
                          tail_raw=values[-1], complete=False)
        else:
            result = dict(kind="unknown", complete=False)
    elif opcode == 0x306B and len(body) == 28 and b"\0" in body[:20]:
        result = dict(kind="global_notice_candidate", label=strict_text(body[:20]),
                      complete=False)
    elif (opcode, len(body)) in SCREEN_RESPONSES:
        result = dict(kind="screen_response_candidate", screen=SCREEN_RESPONSES[opcode, len(body)],
                      complete=False)
    elif opcode == 0x3002 and len(body) in (44, 1580):
        result = dict(kind="screen_response_candidate", screen="거상 상점", complete=False)
    elif opcode == 0x309F and len(body) == 16:
        result = dict(kind="screen_response_candidate", screen="정령 탐색", complete=False)
    elif opcode == 0x2F1C and len(body) == 12 and body[:4] == b"\xff" * 4:
        result = dict(kind="bank_view_candidate", account_balance=int.from_bytes(body[4:], "little"),
                      complete=False)
    elif opcode in (0x0B5C, 0x2FBC) and len(body) >= 4 and len(body) % 8 == 4:
        count = int.from_bytes(body[:4], "little")
        if count != (len(body) - 4) // 8:
            raise ValueError("목록 개수와 본문 길이 불일치")
        if opcode == 0x0B5C:
            names = game_lookup().get("items", {})
            items = [dict(item_id_raw=item, item_name_candidate=names.get(str(item)), quantity=quantity)
                     for item, quantity in struct.iter_unpack("<II", body[4:])]
            result = dict(kind="claimable_items_candidate", items=items, complete=False)
        else:
            entries = [dict(entry_id=entry, value_raw=value)
                       for entry, value in struct.iter_unpack("<II", body[4:])]
            result = dict(kind="npc_options_candidate", entries=entries, complete=False)
    elif opcode == 0x327B and len(body) >= 8 and (len(body) - 8) % 12 == 0:
        count = int.from_bytes(body[6:8], "little")
        if count != (len(body) - 8) // 12:
            raise ValueError("상단 창고 개수와 본문 길이 불일치")
        names = game_lookup().get("items", {})
        items = [dict(item_id_raw=item, item_name_candidate=names.get(str(item)),
                      quantity_candidate=quantity, extra_raw=extra)
                 for item, quantity, extra in struct.iter_unpack("<III", body[8:])]
        result = dict(kind="guild_storage_candidate", items=items, complete=False)
    elif opcode == 0x321F and len(body) >= 4 and (len(body) - 4) % 48 == 0:
        count = int.from_bytes(body[2:4], "little")
        if count != (len(body) - 4) // 48:
            raise ValueError("육의전 매물 개수와 본문 길이 불일치")
        names = game_lookup().get("items", {})
        items = []
        for offset in range(4, len(body), 48):
            listing, item, quantity = struct.unpack_from("<III", body, offset)
            items.append(dict(listing_raw=listing, item_id_raw=item,
                              item_name_candidate=names.get(str(item)), quantity_candidate=quantity))
        result = dict(kind="market_list_candidate", items=items, complete=False)
    elif opcode == 0x1F85 and len(body) == 1204 and body[:4] == b"\0" * 4:
        slots = [dict(slot=i, item_id_raw=item_id, quantity_candidate=quantity, extra_raw=extra)
                 for i, (item_id, quantity, extra) in enumerate(struct.iter_unpack("<III", body[4:]))
                 if item_id]
        result = dict(kind="shared_stash_candidate", slots=slots, complete=False)
    elif opcode == 0x3281 and len(body) == 12 and body[4:8] == b"\x01\0\0\0":
        event, _, value = struct.unpack("<III", body)
        result = dict(kind="attendance_hint_candidate", event_raw=event, value_raw=value, complete=False)
    elif (opcode == 0x0407 and len(body) >= 20
          and body[:4] == body[8:12] == b"\0" * 4):
        entities, tail_count = struct.unpack_from("<HH", body, 12)
        tail_start = len(body) - 12 * tail_count
        if tail_start < 20 + entities * 9:
            raise ValueError("0407 객체 수와 본문 길이 불일치")
        result = dict(kind="map_transition_candidate", entity_count_candidate=entities,
                      tail_count_candidate=tail_count, complete=False)
        offset = 20 if entities == 1 else None
        if entities >= 2 and player_id is not None:
            marker = player_id.to_bytes(2, "little")
            matches = [pos for pos in range(20, tail_start - 54)
                       if body[pos:pos+2] == marker and body[pos+8] in (0x42, 0x43)]
            if len(matches) == 1:
                offset = matches[0]
        elif entities >= 2 and body[28:30] == b"\x4d\x46":
            # Observed short record before the second object in the map snapshot.
            offset = 42
        if offset is not None and offset + 9 <= tail_start and body[offset + 8] in (0x42, 0x43):
            ident, x, y = struct.unpack_from("<IHH", body, offset)
            result.update(entry_entity_id=ident, x_candidate=x, y_candidate=y)
            if player_id == (ident & 0xFFFF):
                map_index = ident >> 16
                map_info = game_lookup().get("maps", {}).get(str(map_index))
                if map_info:
                    result.update(map_index_candidate=map_index, map_name_candidate=map_info["name"])
            portals = related_portals(x, y)
            if portals:
                result["related_portals"] = portals
    elif opcode in (0x0A29, 0x0A2B) and len(body) == 20 and body[:4] == b"\0" * 4:
        balance, cash = struct.unpack_from("<QQ", body, 4)
        result = dict(kind="bank_balance", transaction="deposit" if opcode == 0x0A29 else "withdrawal",
                      account_balance=balance, carried_cash=cash, complete=False)
    elif opcode == 0x0645 and len(body) == 60 and body[:4] == b"\0" * 4:
        label = body[28:40].split(b"\0", 1)[0].decode("cp949", errors="replace")
        result = dict(kind="field_info_response", entry_id=int.from_bytes(body[4:6], "little"),
                      category_raw=body[6], complete=False)
        if label and "\ufffd" not in label:
            result["label_candidate"] = label
    elif opcode == 0x07D9 and len(body) == 20 and body[:4] == b"\0" * 4:
        cash, other = struct.unpack_from("<QQ", body, 4)
        result = dict(kind="shop_wallet_candidate", carried_cash=cash, other_raw=other, complete=False)
    elif opcode == 0x07DC and len(body) == 20 and body[16:] == b"\0" * 4:
        first, slot, token, amount, _ = struct.unpack("<5I", body)
        result = dict(kind="shop_sale_candidate", amount_candidate=amount, slot_raw=slot,
                      first_raw=first, token_raw=token, complete=False)
    elif opcode == 0x03F8 and len(body) >= 8:
        entities, id_count, tail_count, header = struct.unpack_from("<4H", body)
        end = 8 + 2 * id_count
        tail_start = len(body) - 12 * tail_count
        if end > tail_start or (entities == 0 and end != tail_start):
            raise ValueError("03F8 개수와 본문 길이 불일치")
        result = dict(kind="entity_container_candidate", entity_count_candidate=entities,
                      ids_raw=[v for (v,) in struct.iter_unpack("<H", body[8:end])],
                      tail_count_candidate=tail_count, header_raw=header, complete=False)
        if entities and tail_start - end == entities * 22:
            offsets = range(end, tail_start, 22)
            if all(body[offset + 8] in MONSTER_TYPE_CANDIDATES for offset in offsets):
                result["compact_entities"] = []
                for offset in offsets:
                    ident, x, y, code = struct.unpack_from("<IHHB", body, offset)
                    result["compact_entities"].append(dict(
                        body_offset=offset, length=22, entity_id=ident, x_candidate=x,
                        y_candidate=y, type_raw=code, subtype_raw=body[offset+9]))
    elif opcode == 0x7535 and len(body) == 700 and body[:4] == b"\xb0\0\0\0":
        result = dict(kind="secondary_login_screen_candidate", complete=False)
    elif opcode == 0x0034 and body == struct.pack("<II", 1, 1):
        result = dict(kind="secondary_login_transition_candidate", complete=False)
    elif opcode == 0x753A and len(body) == 276 and body[:4] == b"\x03\x01\0\0":
        result = dict(kind="character_selection_candidate", complete=False)
    elif opcode == 0x3201 and len(body) == 16 and body[:4] == b"\x02\0\0\0":
        result = dict(kind="game_entry_candidate", complete=False)
    elif opcode == 0x3201 and body == b"\0" * 4:
        result = dict(kind="game_entry_candidate", variant="short", complete=False)
    elif opcode == 0x2F3C and len(body) == 52 and body[:4] == b"\0" * 4 and not any(body[16:]):
        key, extra, value = struct.unpack_from("<3I", body, 4)
        result = dict(kind="entry_data_candidate", key_raw=key, extra_raw=extra,
                      value_raw=value, complete=False)
    elif opcode == 0x2711 and len(body) == 20 and body[:4] == struct.pack("<I", 1665) and body[4:8] in (
            struct.pack("<I", 11), struct.pack("<I", 12)):
        group, count = struct.unpack_from("<II", body, 8)
        result = dict(kind="server_periodic_candidate", group_raw=group,
                      counter_candidate=count, complete=False)
    elif opcode == 0x2715 and len(body) == 40 and b"\0" in body[4:26]:
        result = dict(kind="announcement_candidate", label=strict_text(body[4:26]),
                      code_raw=int.from_bytes(body[:4], "little"), complete=False)
    elif opcode == 0x1E7C and len(body) == 88 and b"\0" in body[:42]:
        label = strict_text(body[:42])
        time_raw = body[42:61]
        if label and re.fullmatch(rb"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}", time_raw):
            result = dict(kind="timestamped_notice_candidate", label=label,
                          timestamp_raw=time_raw.decode("ascii"), complete=False)
        elif label and not any(body[42:64]):
            result = dict(kind="label_notice_candidate", label=label, complete=False)
        else:
            result = dict(kind="unknown", complete=False)
    elif opcode == 0x061B and len(body) == 8 and body[2:] == b"\xff\xff\x02\0\0\0":
        result = dict(kind="player_id_candidate", entity_id=int.from_bytes(body[:2], "little"),
                      complete=False)
    elif opcode == 0x03F9 and len(body) >= 9:
        ident, x, y, kind = struct.unpack_from("<IHHB", body)
        result = dict(kind="entity_detail_candidate", entity_id=ident, x_candidate=x,
                      y_candidate=y, type_raw=kind, complete=False)
        if len(body) >= 10:
            result["subtype_raw"] = body[9]
        if kind in (0x42, 0x43) and len(body) >= 55:
            result["slots_candidate"] = [
                dict(value_raw=value, suffix_raw=suffix)
                for value, suffix in struct.iter_unpack("<IB", body[10:55])
            ]
    elif opcode == 0x03FA and len(body) == 4:
        ident, value = struct.unpack("<HH", body)
        result = dict(kind="entity_update_candidate", entity_id=ident,
                      value_raw=value, complete=False)
    elif opcode == 0x2787 and len(body) == 8:
        value, index = struct.unpack("<II", body)
        result = dict(kind="battle_sequence_candidate", value_raw=value,
                      sequence_candidate=index, complete=False)
    elif opcode == 0x2777 and len(body) == 82 and body[:16] == struct.pack("<4I", 1, 1, 62, 0):
        item_id, quantity = struct.unpack_from("<II", body, 50)
        result = dict(kind="battle_record_candidate", complete=False)
        if 0 < item_id < 60000 and 0 < quantity < 10000:
            result.update(kind="battle_loot_candidate", item_id_raw=item_id,
                          quantity_candidate=quantity)
            name = game_lookup().get("items", {}).get(str(item_id))
            if name:
                result["item_name_candidate"] = name
    elif opcode == 0x3239 and len(body) == 12:
        result = dict(kind="field_event_packet_candidate", values_raw=struct.unpack("<III", body),
                      complete=False)
    elif opcode == 0x03F0 and len(body) == 4:
        result = dict(kind="short_battle_response", code_raw=int.from_bytes(body, "little"),
                      complete=False)
    elif (opcode == 0x03F0 and body[:4] == b"\x02\0\0\0"
          and (len(body) >= 6065 or (len(body) >= 5554 and body[6:12] == b"\x02\0\0\0\0\0"))):
        result = dict(kind="battle_entry_candidate", snapshot_bytes=len(body),
                      battle_marker=int.from_bytes(body[4:6], "little"), complete=False)
        types = struct.unpack_from("<12H", body, 62)
        occupied = sum(bool(code) for code in types)
        indices = bytes(index if code else 0 for index, code in enumerate(types))
        if occupied and body[86:98] == indices:
            result.update(types_raw=types, occupied_slots_candidate=occupied)
    elif opcode == 0x308C and not body:
        result = dict(kind="battle_end_candidate", complete=False)
    elif opcode == 0x32DF and body == struct.pack("<III", 0, 25, 0):
        result = dict(kind="battle_end_notice_candidate", code_raw=25, complete=False)
    elif opcode == 0x1772 and len(body) in (8, 104):
        first, second = struct.unpack_from("<II", body)
        if len(body) == 8 and first == 2000 and second <= 4000:
            result = dict(kind="satiety_candidate", current=second, complete=False)
        else:
            result = dict(kind="battle_result_pair_candidate", first_raw=first,
                          second_raw=second, body_length=len(body), complete=False)
    elif opcode == 0x0FA4 and body[:1] == b"\x01" and (
            (len(body) >= 611 and body[1] == 12)
            or (len(body) >= 365 and body[1] in (7, 8, 10))):
        result = dict(kind="battle_result_snapshot_candidate", snapshot_bytes=len(body),
                      roster_slots_candidate=body[1], complete=False)
    elif opcode in (0x0611, 0x0613) and body == b"\0" * 4:
        result = dict(kind="equipment_response_candidate",
                      action="착용" if opcode == 0x0611 else "해제", complete=False)
    elif opcode == 0x05FE and body == b"\0" * 4:
        result = dict(kind="equipment_response_candidate", action="교체", complete=False)
    elif opcode == 0x310D and len(body) == 4:
        result = dict(kind="preset_status_candidate", value_raw=int.from_bytes(body, "little"),
                      complete=False)
    else:
        _, _, result = decode_message(raw, direction, port)
        if result["kind"] == "entity_id_candidate":
            result["complete"] = False
        if result["kind"] == "entity_name_or_metadata":
            result["name_cp949"] = strict_text(body[8:29])
            result["affiliation_cp949_candidate"] = strict_text(body[29:44])
    experience_fields(body, result)
    return opcode, result


@dataclass
class Stream:
    session: int
    anchored: bool
    next_seq: int | None = None
    bad_reason: str | None = None
    buffer: bytearray = field(default_factory=bytearray)
    origins: list = field(default_factory=list)
    pending: dict = field(default_factory=dict)
    syn_seq: int | None = None
    player_id: int | None = None
    evidence: PacketEvidence = field(default_factory=PacketEvidence)


class MonitorDecoder:
    def __init__(self, server, source, emit, live=False):
        self.server = server
        self.source = source
        self.emit = emit
        self.live = live
        self.streams = {}
        self.battle_experience = {}
        self.identity = PlayerIdentity()
        self.session_count = 0

    def record(self, key, stream, packet, raw, seq, status, **extra):
        direction, port, src, sport, dst, dport = key
        self.emit(dict(schema="gersang.monitor/1", source=self.source,
                       time=local_time(packet.time_s), unix_s=packet.time_s,
                       frame_first_byte=packet.frame, direction=direction, server_port=port,
                       src=src, sport=sport, dst=dst, dport=dport,
                       session=stream.session, tcp_seq=seq % (1 << 32),
                       boundary="syn" if stream.anchored else "capture_start_candidate",
                       length=len(raw), raw_hex=raw.hex(), status=status, **extra))

    def drain(self, key, stream):
        direction, port, *_ = key
        header = 7 if direction == "S2C" and port == 8000 else 2
        while len(stream.buffer) >= header:
            packet, seq, _ = stream.origins[0]
            length = int.from_bytes(stream.buffer[:2], "little")
            if length < header or (header == 7 and stream.buffer[2] != 0):
                stream.bad_reason = "메시지 헤더 불일치"
                self.flush(key, stream, stream.bad_reason)
                return
            if length > len(stream.buffer):
                return
            raw = bytes(stream.buffer[:length])
            del stream.buffer[:length]
            remaining = length
            while remaining:
                p, start, size = stream.origins[0]
                if remaining < size:
                    stream.origins[0] = (p, start + remaining, size - remaining)
                    break
                remaining -= size
                stream.origins.pop(0)
            opcode = int.from_bytes(raw[3:7], "little") if header == 7 else None
            try:
                _, decoded = decode(raw, direction, port, stream.player_id)
                if decoded is None:
                    continue
                _, _, src, sport, dst, dport = key
                peers = (src, dst) if direction == "S2C" else (dst, src)
                self.identity.observe(stream.session, direction, peers, packet.time_s, decoded)
                if port == 8000 and direction == "S2C":
                    stream.evidence.observe_server(raw, decoded, packet.time_s, seq & 0xFFFFFFFF)
                elif port == 8000 and decoded["kind"] in (
                        "battle_start_request_candidate", "battle_return_request_candidate",
                        "client_battle_records_candidate"):
                    _, _, src, sport, dst, dport = key
                    server_stream = self.streams.get(("S2C", port, dst, dport, src, sport))
                    if server_stream:
                        server_stream.evidence.observe_client(decoded, packet.time_s)
                track_battle_experience(self.battle_experience, stream.session, decoded)
                if decoded["kind"] == "player_id_candidate":
                    stream.player_id = decoded["entity_id"]
                elif "player_id_by_name" in decoded and stream.player_id is None:
                    stream.player_id = decoded["player_id_by_name"]
                elif decoded["kind"] == "character_selection_candidate":
                    stream.player_id = None
                status = ("unknown" if decoded["kind"] == "unknown" else
                          "decoded" if decoded["complete"] else "partial")
            except ValueError as error:
                decoded = {"kind": "decode_error", "error": str(error)}
                status = "unknown"
            self.record(key, stream, packet, raw, seq, status, unit="message",
                        opcode=f"0x{opcode:04X}" if opcode is not None else None,
                        decoded=decoded)

    def flush(self, key, stream, reason):
        if stream.buffer:
            packet, seq, _ = stream.origins[0]
            self.record(key, stream, packet, stream.buffer, seq, "unknown",
                        unit="tcp_fragment", reason=reason)
            stream.buffer.clear()
            stream.origins.clear()
        for seq, packet in sorted(stream.pending.items()):
            self.record(key, stream, packet, packet.payload, seq, "unknown",
                        unit="tcp_fragment", reason=reason)
        stream.pending.clear()

    def feed(self, packet):
        if packet.proto != "TCP":
            return
        inbound = packet.sport in PORTS and (not self.server or packet.src == self.server)
        outbound = packet.dport in PORTS and (not self.server or packet.dst == self.server)
        if inbound == outbound:
            return
        direction, port = ("S2C", packet.sport) if inbound else ("C2S", packet.dport)
        key = (direction, port, packet.src, packet.sport, packet.dst, packet.dport)
        syn = bool(packet.flags & 2)
        stream = self.streams.get(key)
        if stream is None or (syn and packet.seq != stream.syn_seq):
            if stream is not None:
                self.flush(key, stream, "새 TCP 연결 시작")
            self.session_count += 1
            stream = self.streams[key] = Stream(self.session_count, syn)
            if syn:
                stream.syn_seq = packet.seq
                stream.next_seq = packet.seq + 1
            elif self.live:
                stream.bad_reason = "연결 시작 미포착"
        if packet.payload:
            self.push(key, stream, packet, packet.seq + int(syn))
        if packet.flags & 4:
            self.flush(key, stream, "TCP 연결 리셋")
            stream.bad_reason = "종료된 TCP 연결"

    def push(self, key, stream, packet, seq):
        if stream.bad_reason:
            self.record(key, stream, packet, packet.payload, seq, "unknown",
                        unit="tcp_fragment", reason=stream.bad_reason)
            return
        if stream.next_seq is None:
            stream.next_seq = seq
        seq = stream.next_seq + ((seq - stream.next_seq + (1 << 31)) % (1 << 32) - (1 << 31))
        if seq + len(packet.payload) <= stream.next_seq:
            return
        prior = stream.pending.get(seq)
        if prior and not (prior.payload.startswith(packet.payload) or packet.payload.startswith(prior.payload)):
            stream.bad_reason = "TCP 재전송 바이트 충돌"
            self.flush(key, stream, stream.bad_reason)
            self.record(key, stream, packet, packet.payload, seq, "unknown",
                        unit="tcp_fragment", reason=stream.bad_reason)
            return
        if not prior or len(packet.payload) > len(prior.payload):
            stream.pending[seq] = packet
        while stream.pending:
            start = min(stream.pending)
            if start > stream.next_seq:
                break
            segment = stream.pending.pop(start)
            payload = segment.payload[stream.next_seq - start:]
            if payload:
                stream.origins.append((segment, stream.next_seq, len(payload)))
                stream.buffer.extend(payload)
                stream.next_seq += len(payload)
                self.drain(key, stream)
                if stream.bad_reason:
                    return
        if len(stream.pending) > 1024:
            stream.bad_reason = "TCP 누락으로 재조립 대기 한도 초과"
            self.flush(key, stream, stream.bad_reason)

    def finish(self):
        for key, stream in self.streams.items():
            self.flush(key, stream, "TCP 누락 또는 끝까지 수신되지 않은 메시지")
