"""거상 게임 TCP 패킷의 캡처·TCP 재조립·메시지 해석을 맡는 모듈입니다.

계층: 외부 수신(tshark 캡처) + 해석·판단(TCP 재조립, 메시지 디코딩, 연결별 교차 확인).
- capture_packets/interfaces 는 pi_app/services.py 의 캡처 스레드가 부르고, tshark 를 하위 프로세스로 띄워
  한 줄씩 Packet 으로 바꿔 내보낸다.
- MonitorDecoder 는 pi_app/packet_input.py 의 해석 스레드가 Packet 을 feed 하고, 메시지 하나마다
  emit 콜백으로 gersang.monitor/1 레코드(dict)를 넘긴다.
- 메시지 구조는 관찰한 트래픽을 역분석한 것이고 공식 명세가 아니다. 그래서 대부분의 kind 이름에
  _candidate 가 붙는다. 이 파일이 모르는 S2C opcode 는 gersang_pcap_offline_decoder.decode_message 로 넘긴다.
- 맵·아이템·포털 이름은 같은 디렉터리의 gersang_lookup.json 에서 찾는다.
"""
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

# PORTS 는 게임 서버의 TCP 포트 집합입니다(8000: 게임 본 연결, 4011: 말하기·보조 연결).
# 캡처 필터와 MonitorDecoder.feed 가 방향(S2C/C2S)을 가를 때 이 포트로 서버 쪽을 알아본다.
PORTS = {8000, 4011}
# IGNORED_OPCODES 는 해석 결과를 내보내지 않고 버리는 S2C opcode 입니다.
# decode 가 (opcode, None) 을 돌려주면 drain 이 기록하지 않는다. 0x1F82 는 오프라인 해석기가 채팅 후보로 보는
# 메시지이고 0x2713 은 의미가 확인되지 않았다. 판단에 쓰지 않는 잦은 메시지라 기록량을 줄이려는 것으로 보인다.
IGNORED_OPCODES = {0x2713, 0x1F82}
# SHORT_CLIENT_MASK 는 C2S 8000 포트 메시지의 raw[3:] 에 반복 XOR 된 17바이트 키입니다.
# 클라이언트 요청 본문이 이 키로 가려져 있어, 이것으로 풀어야 opcode·값을 읽을 수 있다(관찰로 얻은 값).
SHORT_CLIENT_MASK = b"gerAksang54876321"
# MONSTER_TYPE_CANDIDATES 는 엔티티 레코드의 type 바이트(레코드 offset 8) 가운데 몬스터로 보는 값입니다.
# 22바이트 압축 엔티티 레코드를 다른 바이트열과 가르는 판정 기준이고, pi_app/state.py·world.py 도 import 해 쓴다.
MONSTER_TYPE_CANDIDATES = frozenset((0x44, 0x48, 0x49, 0x4A, 0x4D))
# SCREEN_REQUESTS 는 C2S 8바이트 요청의 opcode → 화면 이름 표입니다.
# 사용자가 어떤 창을 열었는지 표시하려는 것이고, 같은 화면이 여러 opcode 를 가질 수 있다.
SCREEN_REQUESTS = {
    0x2FDE: "인벤토리", 0x2FDC: "공유물품 주막", 0x2FEF: "공유물품 주막",
    0x31AA: "정령 보관소", 0x3007: "옷장", 0x0B5B: "아이템 받기",
    0x326A: "상단 정보", 0x3257: "상단 정보", 0x32A2: "상단 토벌",
    0x32C1: "상단 연구", 0x32A9: "상단 상점", 0x327A: "상단 창고",
    0x3067: "거대 보스", 0x2FC6: "육의전", 0x3055: "육의전",
    0x32E4: "육의전 물품 등록", 0x30A0: "정령 포획 시도",
    0x328B: "시간은 금", 0x05E0: "보유 재산", 0x05E2: "보유 재산",
}
# SCREEN_RESPONSES 는 S2C (opcode, 본문 길이) → 화면 이름 표입니다.
# 같은 opcode 라도 길이가 다르면 다른 메시지일 수 있어 길이까지 맞을 때만 화면 응답으로 본다.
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
# NO_WINDOW 는 Windows 에서 tshark 콘솔 창을 띄우지 않게 하는 subprocess 생성 플래그입니다.
# Linux(Pi)에는 이 상수가 없어 0 이 되고, 같은 코드를 노트북·Pi 양쪽에서 쓰려고 getattr 로 읽는다.
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


@lru_cache(maxsize=1)
def game_lookup():
    """game_lookup 은 gersang_lookup.json(맵·아이템·포털 이름표)을 읽어 돌려줍니다.
    메시지마다 파일을 다시 읽지 않도록 한 번만 읽어 캐시하고, 파일이 없거나 깨졌으면 빈 dict 로 이름 없이 해석을 이어 간다.
    """
    path = Path(__file__).with_name("gersang_lookup.json")
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def related_portals(x, y):
    """related_portals 는 좌표 (x, y) 가 출발점이나 도착점인 포털 목록을 맵 이름과 함께 돌려줍니다.
    맵 전환 직후 캐릭터 좌표만으로 어느 포털을 탔는지 짐작하게 하려는 것이다(좌표는 게임 내 맵 좌표).
    """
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
    """local_time 은 epoch 초를 로컬 시간대 ISO8601(밀리초) 문자열로 바꿉니다.
    기록 레코드의 time 필드를 사람이 읽을 수 있게 하려는 것이고, 기계 비교용으로는 unix_s 를 따로 둔다.
    """
    return datetime.fromtimestamp(epoch).astimezone().isoformat(timespec="milliseconds")


def tshark_path():
    """tshark_path 는 tshark 실행 파일 경로를 찾아 돌려줍니다.
    PATH 에 없을 때 Windows 기본 설치 경로까지 보는 것은 노트북에서도 같은 코드를 쓰기 때문이다. 못 찾으면 RuntimeError.
    """
    path = shutil.which("tshark")
    if path:
        return path
    path = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Wireshark" / "tshark.exe"
    if path.is_file():
        return str(path)
    raise RuntimeError("TShark를 찾을 수 없습니다. TShark 설치 및 실행 경로(PATH)를 확인하세요.")


def interfaces():
    """interfaces 는 `tshark -D` 로 캡처 가능한 어댑터 줄 목록을 돌려줍니다.
    권한·드라이버 문제를 앱에서 바로 알 수 있게, 실패나 빈 목록을 원인 안내가 담긴 RuntimeError 로 바꾼다.
    Windows 에서는 NPF_ 장치 줄만 남긴다. tshark 가 멈출 수 있어 20초 제한을 둔다.
    """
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
    """capture_packets 는 tshark 로 게임 포트의 TCP 를 실시간 캡처해 Packet 을 하나씩 yield 하는 생성기입니다.
    pcap 파싱 없이 tshark 의 필드 출력(-T fields)만 읽어 Pi 의 CPU 부담을 줄이고, 캡처 권한 처리는 dumpcap 에 맡긴다.
    pi_app/services.py 의 캡처 스레드에서 돈다. control.attach 로 프로세스를 넘겨 다른 스레드가 멈출 수 있게 하고,
    control.stopped 가 서 있지 않은데 tshark 가 0 이 아닌 코드로 끝나면 stderr 내용을 RuntimeError 로 올린다.
    seq/ack 는 상대값이 아닌 원래 값(tcp.seq_raw)이고 flags 는 정수, payload 는 bytes 다.
    """
    capture_filter = "ip and tcp and (port 8000 or port 4011)"
    if server:
        capture_filter += f" and host {ipaddress.IPv4Address(server)}"
    fields = ("frame.number", "frame.time_epoch", "ip.src", "ip.dst",
              "tcp.srcport", "tcp.dstport", "tcp.seq_raw", "tcp.ack_raw",
              "tcp.flags", "tcp.payload")
    # -n: 이름 해석 안 함, -p: promiscuous 모드 끔(통과하는 노트북 트래픽만 보면 된다),
    # -l: 줄 단위 flush(파이프 버퍼에 쌓여 지연되지 않게), occurrence=f: 필드가 여러 번 나와도 첫 값만.
    command = [tshark_path(), "-i", interface, "-n", "-p", "-l",
               "-f", capture_filter,
               "-T", "fields", "-E", "occurrence=f"]
    for name in fields:
        command.extend(("-e", name))
    # stderr 를 PIPE 로 두면 읽지 않는 동안 버퍼가 차서 tshark 가 멈출 수 있어 임시 파일로 받는다.
    with tempfile.TemporaryFile() as errors:
        proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=errors,
                                text=True, encoding="utf-8", errors="replace",
                                creationflags=NO_WINDOW)
        control.attach(proc)
        try:
            with proc.stdout:
                for line in proc.stdout:
                    values = line.rstrip("\r\n").split("\t")
                    # 앞 9개 필드가 비면 IP/TCP 가 아닌 줄이라 버린다. payload(마지막 필드)는 ACK 등에서 비어 있을 수 있다.
                    if len(values) != len(fields) or not all(values[:9]):
                        continue
                    frame, stamp, src, dst, sport, dport, seq, ack, flags, raw = values
                    yield Packet("live", int(frame), float(stamp), src, dst, int(sport),
                                 int(dport), "TCP", int(seq), int(ack), int(flags, 16),
                                 bytes.fromhex(raw.replace(":", "")))
            status = proc.wait()
            # 사용자가 멈춘 경우(control.stopped)의 비정상 종료 코드는 오류로 보지 않는다.
            if status and not control.stopped.is_set():
                errors.seek(0)
                raise RuntimeError(errors.read().decode("utf-8", "replace").strip()
                                   or f"TShark 종료 코드 {status}")
        finally:
            # 소비자가 생성기를 중간에 닫거나 예외가 나도 tshark 가 남지 않게 정리한다.
            if proc.poll() is None:
                proc.terminate()
                proc.wait()


def strict_text(raw):
    """strict_text 는 NUL 앞까지의 바이트를 cp949 로 엄격하게 디코딩합니다.
    깨진 바이트를 대체 문자로 넘기지 않고 UnicodeDecodeError(ValueError)로 실패시켜, 구조 추정이 틀린 메시지를 해석 오류로 드러낸다.
    """
    return raw.split(b"\0", 1)[0].decode("cp949")


def read_varuint64_fields(body, offset, count):
    """read_varuint64_fields 는 body[offset:] 에서 7비트 가변 길이 정수(ULEB128) count 개를 읽어 (값 목록, 끝 offset) 을 돌려줍니다.
    경험치 같은 64비트 값을 읽어야 해 5바이트까지만 읽는 오프라인 uleb 와 따로 두었고, 최대 10바이트·64비트로 제한한다.
    잘림·초과·불필요한 0 바이트(비최소 인코딩)는 ValueError 로 알린다. 경계를 잘못 잡았을 때 엉뚱한 값을 받아들이지 않기 위해서다.
    """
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
                # 두 바이트 이상인데 마지막 바이트가 0 이면 더 짧게 쓸 수 있는 값이라 정상 인코딩이 아니다.
                if value > 0xFFFFFFFFFFFFFFFF or (offset - start > 1 and byte == 0):
                    raise ValueError("가변 길이 정수 범위 또는 형식 불일치")
                values.append(value)
                break
        else:
            raise ValueError("가변 길이 정수 한도 초과")
    return values, offset


def experience_fields(body, result):
    """experience_fields 는 전투 진입·전투 결과 스냅샷 본문에서 슬롯별 누적 경험치를 찾아 result 에 더합니다.
    경험치 증가량(track_battle_experience)을 구하려면 전투 전후의 같은 값을 읽어야 하는데, 이 값은 가변 길이 정수 배열 안에 있다.
    슬롯 수가 10 또는 12 인 경우만 다루고, 모든 값이 짝수일 때만 2로 나눈 값을 experience_by_slot 에 넣는다
    (원래 값이 2배로 저장된 것으로 보인다). 형식이 맞지 않으면 아무것도 더하지 않는다.
    """
    try:
        if result["kind"] == "battle_entry_candidate" and result.get("occupied_slots_candidate") in (10, 12):
            # 진입 스냅샷은 body offset 98 부터 슬롯당 27개 가변 정수가 12슬롯분 이어지고, 슬롯의 3번째(index 2) 값이 경험치로 보인다.
            fields, _ = read_varuint64_fields(body, 98, 12 * 27)
            slots = [index for index, code in enumerate(result["types_raw"], 1) if code]
            raw = [fields[(slot - 1) * 27 + 2] for slot in slots]
        elif result["kind"] == "battle_result_snapshot_candidate" and result["roster_slots_candidate"] in (10, 12):
            # 결과 스냅샷은 끝에서부터 첫 슬롯 34개 + 나머지 슬롯당 16개 가변 정수가 본문 끝까지 이어진다고 본다.
            # 바이트 값이 128 미만인 자리(가변 정수의 끝 바이트)를 세어 시작 위치를 뒤에서 거꾸로 찾는다.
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
    # 경험치 후보 값이 모두 짝수여야 한다는 조건이 잘못 잡은 경계를 거르는 검사 역할을 한다.
    if len(raw) == expected and all(value % 2 == 0 for value in raw):
        result["experience_by_slot"] = [value // 2 for value in raw]
        if slots is not None:
            result["experience_slots"] = slots


def track_battle_experience(active, session, decoded):
    """track_battle_experience 는 같은 세션의 전투 진입 경험치와 결과 스냅샷 경험치를 비교해 증가량을 decoded 에 더합니다.
    두 메시지 사이에 상태를 들고 있어야 증가량을 낼 수 있어, active(세션 → (전투 표식, 경험치, 슬롯))에 진입값을 보관한다.
    증가량에 음수가 있으면 짝이 맞지 않은 것으로 보고 experience_comparison 만 남긴다. 캐릭터 선택·맵 전환은 보관값을 버린다.
    """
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
    """PlayerIdentity 는 보조 연결(4011)의 캐릭터 시작 이름을 최근 게임 진입 세션과 이어 본캐 객체 id 를 찾습니다.
    본캐 id 를 알려 주는 0x061B 를 놓쳤을 때, 이름이 같은 엔티티 이름 메시지(0x03FD)에서 id 를 얻으려는 보조 경로다.
    entries: peers(서버, 클라이언트 IP) → {세션: 게임 진입 시각}, names: 세션 → 캐릭터 이름. 시간 단위는 초.
    """

    def __init__(self):
        """__init__ 은 빈 진입 기록과 이름표를 만듭니다.
        상태는 MonitorDecoder 하나가 해석 스레드에서만 쓰므로 락이 없다.
        """
        self.entries = {}
        self.names = {}

    def observe(self, session, direction, peers, stamp, decoded):
        """observe 는 해석된 메시지 하나를 보고 진입 기록·이름표를 갱신하거나 decoded 에 player_id_by_name 을 더합니다.
        게임 진입 뒤 5초 안에 보조 연결의 이름이 오고 그 사이 진입한 세션이 하나뿐일 때만 이어, 다중 접속에서 잘못 잇지 않게 한다.
        """
        kind = decoded["kind"]
        if direction == "S2C" and kind == "character_selection_candidate":
            self.names.pop(session, None)
            self.entries.get(peers, {}).pop(session, None)
        elif direction == "S2C" and kind == "game_entry_candidate":
            entries = self.entries.setdefault(peers, {})
            # 5초보다 오래된 진입 기록은 이름과 이을 수 없으니 버린다.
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
            # 0x8000 이상은 몬스터 등 비플레이어 객체 id 로 보여 제외한다.
            if name and decoded["name_cp949"] == name and 0 < ident < 0x8000:
                decoded["player_id_by_name"] = ident


class PacketEvidence:
    """PacketEvidence 는 한 S2C 연결에서 앞서 받은 메시지와 대조해 지금 메시지의 필드를 확인·보강합니다.
    메시지 하나만으로는 확실하지 않은 의미(전투 거절, 내장된 엔티티, 처치 수)를 앞뒤 메시지 관계로 판단하기 위해서다.
    연결별 Stream 마다 하나씩 있고, 해석 스레드에서만 쓴다. 시각은 패킷 epoch 초.
    """

    def __init__(self):
        """__init__ 은 엔티티 표본·전투 상태·전투 요청 시각 등 연결의 기억을 비웁니다.
        objects 는 엔티티 앞 9바이트 → 최근 본문 표본(최대 4개) 이고 LRU 순서를 위해 OrderedDict 다.
        """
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
        """observe_server 는 S2C 메시지 하나로 연결 상태를 갱신하고 decoded 에 판단 결과(battle_state 등)를 더합니다.
        전투 거절은 "전투 요청 → 0.1초 안의 0x3239 필드 이벤트 → 그 바로 다음 메시지가 코드 14 인 0x03F0" 순서로만 확정한다.
        코드 14 하나만으로는 다른 의미일 수 있어 순서와 시간으로 좁힌 것이다. seq 는 이 메시지 첫 바이트의 32비트 TCP seq.
        """
        kind = decoded["kind"]
        # raw[0:2] 길이, raw[2] 0, raw[3:7] opcode 다음이 본문이다.
        body = raw[7:]
        # 이벤트 후보는 바로 다음 메시지 하나에만 유효하므로 매 메시지마다 꺼내고 지운다.
        event = self.event_candidate
        self.event_candidate = None
        if kind == "field_event_packet_candidate" and self.last_battle_request is not None and seq is not None:
            elapsed = stamp - self.last_battle_request
            if 0 <= elapsed <= 0.1:
                request_delay_ms = round(elapsed * 1000, 1)
                decoded["battle_request_delay_ms"] = request_delay_ms
                decoded["battle_state"] = "event_pending"
                self.battle_state = "event_pending"
                # 다음 메시지가 바로 이어 붙었는지 보려고 이 메시지 끝의 seq(32비트로 감음)를 기억한다.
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
        # 캐릭터 선택 화면으로 돌아가면 이전 캐릭터의 엔티티·전투 기억은 쓸모가 없다.
        if kind == "character_selection_candidate":
            self.objects.clear()
            self.roster = self.battle = None
            self.attack_patterns.clear()
            self.counting_attacks = False
            self.last_battle_request = None
        elif kind == "entity_detail_candidate" and len(body) >= 20:
            # 앞 9바이트(id u32, x u16, y u16, type u8)를 키로, 같은 엔티티의 다른 본문 표본을 최근 순으로 4개까지 둔다.
            key = body[:9]
            samples = self.objects.setdefault(key, [])
            if body not in samples:
                samples.insert(0, body)
                del samples[4:]
            self.objects.move_to_end(key)
            # 메모리 상한: 엔티티 키 4096개를 넘으면 가장 오래 안 본 것부터 버린다.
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
            # 20초 안의 0x044D 로스터와 진입 스냅샷의 슬롯 type 24바이트(body[62:86])가 같은지 기록한다.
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

        # 컨테이너·맵 전환·결과 스냅샷 안에 앞서 본 0x03F9 엔티티 본문이 그대로 들어 있는지 찾는다.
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
        """find_embedded 는 body 안에서 앞서 본 엔티티 본문 표본과 같은 바이트열을 찾아 레코드 목록을 돌려줍니다.
        이 메시지들의 엔티티 구간 형식을 모두 알지 못해, 이미 아는 바이트열과의 일치로 위치·좌표를 얻는다.
        한 offset 에서 여러 표본이 맞으면 가장 긴 것을 쓰고 그 길이만큼 건너뛴다. 좌표는 게임 맵 좌표 후보.
        """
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
        """adjacent_compact_entities 는 찾은 엔티티 앞뒤로 22바이트 간격으로 붙은 몬스터 레코드를 더 찾아 offset 순으로 돌려줍니다.
        몬스터 레코드는 처음 보는 것도 많아 표본 일치(find_embedded)만으로는 놓치므로, 알려진 레코드를 기준점으로 이웃을 읽는다.
        같은 맵(id 상위 16비트), 몬스터 type, 레코드 끝 7바이트가 0 이라는 조건이 모두 맞을 때까지만 이어 간다.
        """
        records = {}
        occupied = [(entry["body_offset"], entry["body_offset"] + entry["length"])
                    for entry in embedded]
        for anchor in embedded:
            map_index = anchor["entity_id"] >> 16
            for step, start in ((-22, anchor["body_offset"] - 22),
                                (22, anchor["body_offset"] + anchor["length"])):
                offset = start
                while 0 <= offset <= len(body) - 22:
                    # 이미 찾은 레코드 구간과 겹치면 그 방향 탐색을 멈춘다.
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
        """observe_client 는 같은 연결의 C2S 메시지로 전투 요청 시각·처치 수·복귀 표식 일치를 기록합니다.
        서버 응답(observe_server)과 짝을 지으려면 클라이언트 요청을 같은 PacketEvidence 에 남겨야 한다.
        MonitorDecoder.drain 이 C2S 스트림의 메시지를 반대 방향 S2C 스트림의 evidence 로 넘겨 부른다.
        """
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
                    # 공격 보고 레코드의 words[4:8] 조합이 서로 다르면 다른 대상으로 보고, 그 가짓수를 처치 수 추정으로 쓴다.
                    self.attack_patterns.add(tuple(record["words_raw"][4:8]))
            if found:
                decoded["estimated_kills"] = len(self.attack_patterns)
                decoded["estimated_kills_added"] = len(self.attack_patterns) - previous_count
        if decoded["kind"] == "battle_return_request_candidate" and self.battle:
            entered, marker = self.battle
            # 진입 뒤 900초(15분) 안의 복귀 요청만 같은 전투로 본다.
            if 0 <= stamp - entered <= 900:
                decoded["battle_marker_match"] = decoded["battle_marker"] == marker
                if decoded["battle_marker_match"]:
                    self.battle = None


def position_updates(body):
    """position_updates 는 0x03EE 본문(개수 1바이트 + [id, x, y 가변 정수 + 1바이트] 반복)을 위치 갱신 목록으로 해석합니다.
    오프라인 해석기의 0x03EE 해석(x·y 각 1바이트)과 달리 x·y 도 가변 정수로 읽는다. 실시간 해석은 이쪽을 쓴다.
    값이 32비트를 넘거나 비최소 인코딩·길이 불일치면 ValueError 를 낸다.
    """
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
    """decode 는 재조립된 메시지 하나를 방향·서버 포트에 맞춰 해석해 (opcode 또는 None, 결과 dict 또는 None) 을 돌려줍니다.
    결과가 None 이면 기록할 필요가 없는 메시지(keepalive 등)다. 구조가 맞지 않으면 ValueError 로 알린다.
    C2S 8000 은 opcode 가 SHORT_CLIENT_MASK 로 가려져 있어 길이로 먼저 가르고 풀어서 본다. S2C 8000 은 raw[3:7] 이 opcode 다.
    player_id 는 이 연결에서 알아낸 본캐 객체 id 로, 0x0407 맵 전환에서 본캐 레코드를 고를 때 쓴다.
    """
    # 4011 C2S: 캐릭터 시작(raw[2:4]=0x0001, raw[10:12]=뒤따르는 이름 길이, NUL 로 끝나는 cp949 이름).
    if (direction == "C2S" and port == 4011 and len(raw) >= 14
            and raw[2:4] == b"\x01\0" and raw[-1] == 0
            and int.from_bytes(raw[10:12], "little") == len(raw) - 12):
        return None, dict(kind="aux_character_start_candidate", name=strict_text(raw[12:]),
                          complete=False)
    # 4011 S2C: 0x0E 는 반복 말하기(본문 앞에 '0'), 0x0C 는 주변 말하기. raw[4:8] 보낸이 id, raw[8:10] 이름 길이.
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
    # 4011 C2S 의 4바이트 고정 메시지는 내용이 없는 주기 신호로 보여 기록하지 않는다.
    if direction == "C2S" and port == 4011 and raw == b"\x04\x00\x00\x00":
        return None, None
    if direction == "C2S" and port == 4011 and raw == b"\x04\x00\x04\x00":
        return None, dict(kind="battle_field_signal_candidate", code_raw=4, complete=False)
    # 4011 C2S 10바이트: 이동 목표 격자(맵 index, 격자 x, y). 맵 이름표에 있는 맵일 때만 받아들인다.
    if (direction == "C2S" and port == 4011 and len(raw) == 10
            and raw[:4] == b"\x0a\0\x03\0"):
        map_index, grid_x, grid_y = struct.unpack_from("<3H", raw, 4)
        map_info = game_lookup().get("maps", {}).get(str(map_index))
        if map_info:
            return None, dict(kind="movement_grid_candidate", map_index=map_index,
                              map_name=map_info["name"], grid_x=grid_x, grid_y=grid_y,
                              complete=False)
    if direction == "C2S" and port == 8000:
        # 24바이트: raw[19:23] 을 마스크 16~19번째 바이트로 풀어 4바이트가 모두 0 이면 전투 시작 요청,
        # 뒤 2바이트가 FFFF 이면 앞 2바이트가 전투 표식인 복귀 요청으로 본다.
        if len(raw) == 24:
            suffix = bytes(raw[i+3] ^ SHORT_CLIENT_MASK[i % len(SHORT_CLIENT_MASK)]
                           for i in range(16, 20))
            if suffix == b"\0" * 4:
                return None, dict(kind="battle_start_request_candidate", complete=False)
            if suffix[2:] == b"\xff\xff" and any(suffix[:2]):
                return None, dict(kind="battle_return_request_candidate",
                                  battle_marker=int.from_bytes(suffix[:2], "little"), complete=False)
        # 짧은 요청: raw[3:-1] 을 마스크로 푼다. 마지막 1바이트는 마스크 대상이 아니다(검사 바이트로 보인다).
        # view[0:2] 가 opcode, view[2:4] 는 0, 그 뒤가 값이다.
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
            # 0x30DE: 클라이언트가 보내는 전투 거부 알림. 값 두 개를 u32 LE 로 읽어 화면에 표시한다(README).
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
        # 20바이트 C2S 는 내용을 풀지 않고 이동 패킷 후보로만 표시한다.
        if len(raw) == 20:
            return None, dict(kind="client_movement_candidate", complete=False)
        # 72 + 44k 바이트: view[16:20]==0 이면 view[20:24] tick 과 view[24:] 의 44바이트(u32 11개) 레코드 반복으로 본다.
        # 레코드 type 0x2043 이고 words[0]==5 이면 공격 보고로 보고, words[4] 로 words[5:8] 을 XOR 해 정규화한다.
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
    # 여기부터는 S2C 8000 만 다룬다. 나머지 방향·포트는 구조를 모르는 메시지다.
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
    # 0x328C: "시간은 금" 목적지 목록. body[1] 이 개수이고 16바이트(slot, map, extra, x, y) 레코드가 이어진다.
    elif opcode == 0x328C and len(body) >= 4 and body[0] == 0 and body[2:4] == b"\0\0":
        count = body[1]
        if 4 + count * 16 != len(body):
            raise ValueError("시간은 금 목적지 목록 길이 불일치")
        maps = game_lookup().get("maps", {})
        destinations = [dict(slot=slot, map_index=index, map_name=maps.get(str(index), {}).get("name"),
                             x_candidate=x, y_candidate=y, extra_raw=extra)
                        for slot, index, extra, x, y in struct.iter_unpack("<HHIII", body[4:])]
        result = dict(kind="timed_destinations_candidate", destinations=destinations, complete=False)
    # 0x0709: 시간은 금 이동 결과. 맵 이름표에 있는 맵이면 맵 전환으로 본다.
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
    # 0x0407: 맵 진입 스냅샷. body[12:14] 엔티티 수, body[14:16] 끝 12바이트 꼬리 레코드 수.
    # 본캐 레코드 위치를 찾아 좌표·맵을 읽는다(type 0x42·0x43 은 플레이어 계열로 보인다).
    elif (opcode == 0x0407 and len(body) >= 20
          and body[:4] == body[8:12] == b"\0" * 4):
        entities, tail_count = struct.unpack_from("<HH", body, 12)
        tail_start = len(body) - 12 * tail_count
        if tail_start < 20 + entities * 9:
            raise ValueError("0407 객체 수와 본문 길이 불일치")
        result = dict(kind="map_transition_candidate", entity_count_candidate=entities,
                      tail_count_candidate=tail_count, complete=False)
        # 엔티티가 하나면 첫 레코드(offset 20)가 본캐다. 여럿이면 본캐 id 하위 16비트가 한 번만 나오는 위치를 쓴다.
        offset = 20 if entities == 1 else None
        if entities >= 2 and player_id is not None:
            marker = player_id.to_bytes(2, "little")
            matches = [pos for pos in range(20, tail_start - 54)
                       if body[pos:pos+2] == marker and body[pos+8] in (0x42, 0x43)]
            if len(matches) == 1:
                offset = matches[0]
        elif entities >= 2 and body[28:30] == b"\x4d\x46":
            # 맵 스냅샷에서 두 번째 객체 앞에 짧은 레코드가 관찰된 경우다.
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
    # 0x03F8: 엔티티 컨테이너. 헤더 u16 4개(엔티티 수, id 수, 꼬리 수, 헤더) + id 목록 + 엔티티 구간 + 12바이트 꼬리.
    # 엔티티 구간이 정확히 22바이트 × 수이면 압축 엔티티 레코드로 읽는다. type 이 몬스터·유저인 레코드만 넣는다.
    # 예전에는 하나라도 몬스터가 아니면 전부 버려, 유저·NPC 가 섞인 컨테이너의 몬스터가 모두 유형 미분류로 남았다.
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
            offsets = [offset for offset in range(end, tail_start, 22)
                       if body[offset + 8] in MONSTER_TYPE_CANDIDATES or body[offset + 8] in (0x42, 0x43)]
            if offsets:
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
    # 0x2777: 전투 기록. body[50:58] 의 아이템 id·수량이 그럴듯한 범위면 전리품으로 본다.
    elif opcode == 0x2777 and len(body) == 82 and body[:16] == struct.pack("<4I", 1, 1, 62, 0):
        item_id, quantity = struct.unpack_from("<II", body, 50)
        result = dict(kind="battle_record_candidate", complete=False)
        if 0 < item_id < 60000 and 0 < quantity < 10000:
            result.update(kind="battle_loot_candidate", item_id_raw=item_id,
                          quantity_candidate=quantity)
            name = game_lookup().get("items", {}).get(str(item_id))
            if name:
                result["item_name_candidate"] = name
    # 0x3239: 필드 이벤트. 전투 요청 직후에 오면 PacketEvidence 가 전투 거절 판단에 쓴다.
    elif opcode == 0x3239 and len(body) == 12:
        result = dict(kind="field_event_packet_candidate", values_raw=struct.unpack("<III", body),
                      complete=False)
    # 0x03F0 4바이트: 짧은 전투 응답 코드(14 는 전투 거절 후보).
    elif opcode == 0x03F0 and len(body) == 4:
        result = dict(kind="short_battle_response", code_raw=int.from_bytes(body, "little"),
                      complete=False)
    # 0x03F0 긴 본문: 전투 진입 스냅샷. body[4:6] 전투 표식, body[62:86] 슬롯 12개 type(u16),
    # body[86:98] 은 차 있는 슬롯의 index 목록과 같아야 슬롯 정보로 인정한다.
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
    # 0x1772 8바이트에서 첫 값 2000 이면 둘째 값이 포만감(최대 4000)으로 보인다.
    elif opcode == 0x1772 and len(body) in (8, 104):
        first, second = struct.unpack_from("<II", body)
        if len(body) == 8 and first == 2000 and second <= 4000:
            result = dict(kind="satiety_candidate", current=second, complete=False)
        else:
            result = dict(kind="battle_result_pair_candidate", first_raw=first,
                          second_raw=second, body_length=len(body), complete=False)
    # 0x0FA4: 전투 결과 스냅샷. body[1] 이 로스터 슬롯 수(7·8·10·12)이고 슬롯 수에 따라 최소 길이가 다르다.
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
    # 여기서 모르는 opcode 는 오프라인 해석기에 맡긴다. 0x03FD 이름은 엄격 디코딩(strict_text)으로 다시 읽는다.
    else:
        _, _, result = decode_message(raw, direction, port)
        if result["kind"] == "entity_id_candidate":
            result["complete"] = False
        if result["kind"] == "entity_name_or_metadata":
            result["name_cp949"] = strict_text(body[8:29])
            result["affiliation_cp949_candidate"] = strict_text(body[29:44])
    # 모든 S2C 결과에 경험치 필드 추출을 시도한다(해당 kind 가 아니면 아무것도 하지 않는다).
    experience_fields(body, result)
    return opcode, result


@dataclass
class Stream:
    """Stream 은 한 방향 TCP 흐름(서버 포트·양 끝 주소로 구분)의 재조립 상태입니다.
    TCP 세그먼트가 순서 없이·겹쳐 오므로 다음에 기대하는 seq 와 대기 세그먼트를 들고 있어야 메시지 경계를 되찾는다.
    session: 연결 번호(새 SYN 마다 증가), anchored: SYN 부터 봤는지, next_seq: 다음 바이트의 seq(32비트를 넘어 계속 증가),
    bad_reason: 재조립을 포기한 이유(설정되면 이후 조각은 해석 없이 기록), buffer/origins: 아직 메시지가 되지 않은 바이트와
    그 바이트가 온 (패킷, 시작 seq, 길이), pending: 앞이 비어 기다리는 seq → 패킷, player_id: 이 연결의 본캐 id.
    """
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
    """MonitorDecoder 는 Packet 을 받아 연결별로 TCP 를 재조립하고 메시지마다 해석 레코드를 emit 으로 넘깁니다.
    캡처(외부 수신)와 판단(pi_app) 사이에서 바이트 흐름을 메시지 단위로 바꾸는 유일한 곳이다.
    한 해석 스레드(pi_app/packet_input.py)가 feed·finish 를 부르고 emit 도 그 스레드에서 불린다. 락이 없다.
    """
    def __init__(self, server, source, emit, live=False):
        """__init__ 은 서버 주소 필터·출처 이름·emit 콜백과 빈 연결 표를 받습니다.
        live=True 이면 SYN 을 못 본 연결은 메시지 경계를 알 수 없어 해석하지 않고 조각으로만 기록한다(실시간 오판 방지).
        server 가 비어 있으면 포트만으로 방향을 가른다.
        """
        self.server = server
        self.source = source
        self.emit = emit
        self.live = live
        self.streams = {}
        self.battle_experience = {}
        self.identity = PlayerIdentity()
        self.session_count = 0

    def record(self, key, stream, packet, raw, seq, status, **extra):
        """record 는 메시지나 TCP 조각 하나를 gersang.monitor/1 스키마 dict 로 만들어 emit 합니다.
        모든 출력의 필드 구성을 한 곳에서 맞추려는 것이다. tcp_seq 는 32비트로 감은 값이고, status 는 decoded/partial/unknown.
        """
        direction, port, src, sport, dst, dport = key
        self.emit(dict(schema="gersang.monitor/1", source=self.source,
                       time=local_time(packet.time_s), unix_s=packet.time_s,
                       frame_first_byte=packet.frame, direction=direction, server_port=port,
                       src=src, sport=sport, dst=dst, dport=dport,
                       session=stream.session, tcp_seq=seq % (1 << 32),
                       boundary="syn" if stream.anchored else "capture_start_candidate",
                       length=len(raw), raw_hex=raw.hex(), status=status, **extra))

    def drain(self, key, stream):
        """drain 은 버퍼 앞에서 완성된 메시지를 길이 헤더로 잘라내 해석·교차 확인·기록을 합니다.
        TCP 는 메시지 경계를 모르므로 앞 2바이트 길이(LE)로 자른다. S2C 8000 은 7바이트 헤더(raw[2]==0)를 요구한다.
        헤더가 맞지 않으면 경계를 잃은 것이라 bad_reason 을 세우고 남은 바이트를 조각으로 흘려보낸다.
        """
        direction, port, *_ = key
        header = 7 if direction == "S2C" and port == 8000 else 2
        while len(stream.buffer) >= header:
            packet, seq, _ = stream.origins[0]
            length = int.from_bytes(stream.buffer[:2], "little")
            if length < header or (header == 7 and stream.buffer[2] != 0):
                stream.bad_reason = "메시지 헤더 불일치"
                self.flush(key, stream, stream.bad_reason)
                return
            # 메시지가 아직 다 오지 않았다. 다음 세그먼트를 기다린다.
            if length > len(stream.buffer):
                return
            raw = bytes(stream.buffer[:length])
            del stream.buffer[:length]
            # 메시지 길이만큼 origins 에서 소비해, 다음 메시지의 첫 바이트가 어느 패킷·seq 에서 왔는지 맞춘다.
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
                # 기록하지 않기로 한 메시지(IGNORED_OPCODES, keepalive).
                if decoded is None:
                    continue
                _, _, src, sport, dst, dport = key
                peers = (src, dst) if direction == "S2C" else (dst, src)
                self.identity.observe(stream.session, direction, peers, packet.time_s, decoded)
                if port == 8000 and direction == "S2C":
                    stream.evidence.observe_server(raw, decoded, packet.time_s, seq & 0xFFFFFFFF)
                # 전투 요청·복귀·공격 기록은 C2S 이지만 판단은 S2C 쪽 evidence 가 하므로 반대 방향 스트림을 찾아 넘긴다.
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
            # 구조가 맞지 않은 메시지도 버리지 않고 원본 바이트와 오류를 기록한다. 다른 예외는 호출자(해석 스레드)로 올라간다.
            except ValueError as error:
                decoded = {"kind": "decode_error", "error": str(error)}
                status = "unknown"
            self.record(key, stream, packet, raw, seq, status, unit="message",
                        opcode=f"0x{opcode:04X}" if opcode is not None else None,
                        decoded=decoded)

    def flush(self, key, stream, reason):
        """flush 는 버퍼와 대기 중인 세그먼트를 해석 없이 tcp_fragment 로 기록하고 비웁니다.
        재조립을 이어 갈 수 없을 때(연결 리셋·누락·충돌·종료)에도 받은 바이트를 잃지 않고 남기기 위해서다.
        """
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
        """feed 는 캡처한 Packet 하나를 해당 방향의 Stream 에 넣고 재조립을 진행합니다.
        서버 포트·서버 주소로 S2C/C2S 를 정하고, 같은 키에 seq 가 다른 SYN 이 오면 새 연결로 보고 이전 흐름을 flush 한다.
        RST(flags & 4)를 보면 남은 것을 flush 하고 이후 조각은 해석하지 않는다. FIN 은 여기서 다루지 않는다.
        """
        if packet.proto != "TCP":
            return
        inbound = packet.sport in PORTS and (not self.server or packet.src == self.server)
        outbound = packet.dport in PORTS and (not self.server or packet.dst == self.server)
        # 양쪽 다 서버처럼 보이거나 둘 다 아니면 방향을 정할 수 없어 버린다.
        if inbound == outbound:
            return
        direction, port = ("S2C", packet.sport) if inbound else ("C2S", packet.dport)
        key = (direction, port, packet.src, packet.sport, packet.dst, packet.dport)
        syn = bool(packet.flags & 2)
        stream = self.streams.get(key)
        # 같은 seq 의 SYN 은 재전송이라 기존 스트림을 그대로 쓴다.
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
            # SYN 은 seq 하나를 차지하므로 SYN 에 실린 데이터는 seq+1 부터다.
            self.push(key, stream, packet, packet.seq + int(syn))
        if packet.flags & 4:
            self.flush(key, stream, "TCP 연결 리셋")
            stream.bad_reason = "종료된 TCP 연결"

    def push(self, key, stream, packet, seq):
        """push 는 세그먼트를 seq 순서로 맞춰 버퍼에 이어 붙이고, 이어진 만큼 drain 합니다.
        재전송·순서 뒤바뀜·겹침을 처리하려고 앞이 빈 세그먼트는 pending 에 두고, 같은 seq 의 내용이 다르면 재조립을 포기한다.
        대기 세그먼트가 1024개를 넘으면 누락으로 보고 포기한다(메모리 상한).
        """
        if stream.bad_reason:
            self.record(key, stream, packet, packet.payload, seq, "unknown",
                        unit="tcp_fragment", reason=stream.bad_reason)
            return
        # SYN 을 못 본 오프라인 흐름은 처음 받은 seq 를 시작점으로 삼는다.
        if stream.next_seq is None:
            stream.next_seq = seq
        # 32비트 seq 를 next_seq 기준 ±2^31 범위로 펼쳐, seq 가 0 으로 감겨도 계속 증가하는 값으로 다룬다.
        seq = stream.next_seq + ((seq - stream.next_seq + (1 << 31)) % (1 << 32) - (1 << 31))
        # 이미 받은 범위 안의 재전송은 버린다.
        if seq + len(packet.payload) <= stream.next_seq:
            return
        # 같은 시작 seq 의 두 세그먼트는 한쪽이 다른 쪽의 앞부분이어야 한다. 아니면 어느 바이트가 맞는지 알 수 없다.
        # 시작 seq 가 다른 겹침은 여기서 비교하지 않고 앞서 온 바이트를 쓴다.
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
            # next_seq 앞에서 시작한 세그먼트는 이미 받은 앞부분을 잘라 낸다.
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
        """finish 는 캡처가 끝났을 때 모든 연결에 남은 바이트를 조각으로 기록합니다.
        끝까지 오지 않은 메시지나 누락 뒤 대기 세그먼트를 조용히 잃지 않기 위해서다.
        """
        for key, stream in self.streams.items():
            self.flush(key, stream, "TCP 누락 또는 끝까지 수신되지 않은 메시지")
