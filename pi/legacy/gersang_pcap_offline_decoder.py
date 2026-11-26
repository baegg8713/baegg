#!/usr/bin/env python3
"""거상 PCAPNG 캡처 파일을 오프라인으로 해석하는 도구입니다(표준 라이브러리만 사용).

계층: 도구·테스트(오프라인 분석). 동시에 실시간 해석(packet_monitor_core)이 Packet·decode_message·uleb 를 import 해 쓰는
공용 기반이기도 하다. 노트북에서 Wireshark 로 저장한 캡처를 명령줄로 해석할 때 직접 실행한다.

선택한 게임 TCP 연결을 원래 seq 번호로 재조립하고 재전송을 제거한 뒤, 실험으로 확인한 메시지 구조를 해석한다.
모르는 바이트는 그대로 보존하고, 암호화된 본문은 풀지 않는다.
결과는 --out 디렉터리의 CSV·JSONL·summary.json 이다.

Ethernet/IPv4/TCP 로 저장한 Wireshark PCAPNG 로 시험했다.
예:
  py -3 gersang_pcap_offline_decoder.py --idle idle_wifi.pcapng --move move_wifi.pcapng --out decoded

관찰한 트래픽을 역분석한 것이며 공식 프로토콜 명세가 아니다.
"""
import argparse
import csv
import json
import struct
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path

# SERVER 는 오프라인 분석에서 게임 서버로 보는 고정 IPv4 주소입니다.
# 캡처 파일에서 게임 트래픽만 고르고 방향(S2C/C2S)을 정하는 기준이다. 서버가 바뀌면 이 값을 고쳐야 한다(명령줄 옵션은 없다).
SERVER = '211.233.83.84'
# GAME_PORTS 는 게임 서버의 TCP 포트 집합입니다(8000: 게임 본 연결, 4011: 보조 연결).
# 같은 서버의 다른 서비스 트래픽을 섞지 않으려고 포트까지 맞는 프레임만 고른다.
GAME_PORTS = {8000, 4011}

@dataclass
class Packet:
    """Packet 은 캡처한 IP 프레임 하나(TCP 또는 UDP)의 주소·seq·flags·payload 를 담는 값입니다.
    오프라인 pcapng 파서와 실시간 tshark 캡처(packet_monitor_core.capture_packets)가 같은 형태로 해석기에 넘기려고 함께 쓴다.
    capture: 출처 이름(파일 stem 또는 "live"), frame: 프레임 번호, time_s: epoch 초, seq/ack: 원래(상대값 아닌) 32비트 값,
    flags: TCP flags 바이트, payload: TCP/UDP 본문 bytes. UDP 는 seq·ack·flags 가 0 이다.
    """
    capture: str
    frame: int
    time_s: float
    src: str
    dst: str
    sport: int
    dport: int
    proto: str
    seq: int
    ack: int
    flags: int
    payload: bytes


def read_pcapng(path):
    """read_pcapng 는 PCAPNG 파일 전체를 읽어 Ethernet/IPv4 의 TCP·UDP 프레임을 Packet 목록으로 돌려줍니다.
    Wireshark 없이 표준 라이브러리만으로 분석하려고 블록 구조를 직접 읽는다. Pi 의 실시간 경로는 이 함수를 쓰지 않는다.
    SHB 의 byte-order magic 으로 엔디언을 정하고, IDB 마다 linktype 과 시간 해상도(if_tsresol)를 기억한다.
    VLAN 태그는 건너뛰고, IP 조각(fragment offset ≠ 0)과 Ethernet 이 아닌 linktype 은 버린다. 블록이 깨졌으면 ValueError.
    """
    raw = Path(path).read_bytes()
    off = 0
    frames = []
    ts_divs = []
    linktypes = []
    frame_num = 0
    endian = '<'
    while off + 12 <= len(raw):
        btype, blen = struct.unpack_from(endian + 'II', raw, off)
        # Section Header Block: 엔디언이 바뀔 수 있으므로 magic 으로 다시 정하고 길이를 다시 읽는다. 섹션마다 인터페이스 목록이 새로 시작된다.
        if btype == 0x0A0D0D0A:
            bom = raw[off+8:off+12]
            if bom == b'\x4d\x3c\x2b\x1a': endian = '<'
            elif bom == b'\x1a\x2b\x3c\x4d': endian = '>'
            else: raise ValueError('Invalid PCAPNG byte-order magic')
            btype, blen = struct.unpack_from(endian + 'II', raw, off)
            ts_divs.clear()
            linktypes.clear()
        if blen < 12 or off + blen > len(raw):
            raise ValueError(f'Corrupt PCAPNG block offset={off} length={blen}')
        # 블록 끝 4바이트에 같은 길이가 반복되어야 정상 블록이다.
        if struct.unpack_from(endian+'I',raw,off+blen-4)[0] != blen:
            raise ValueError(f'PCAPNG block trailer invalid at {off}')
        if btype == 1:  # Interface Description Block(IDB)
            linktype = struct.unpack_from(endian+'H',raw,off+8)[0]
            ts_res = 1_000_000
            k = off+16
            while k+4 <= off+blen-4:
                code,length = struct.unpack_from(endian+'HH',raw,k)
                k += 4
                if code == 0: break
                # 옵션 9(if_tsresol): 최상위 비트가 0 이면 10^-n 초, 1 이면 2^-n 초 단위. 기본은 마이크로초.
                if code == 9 and length:
                    n = raw[k]
                    ts_res = 10**n if n < 128 else 2**(n-128)
                k += ((length+3)//4)*4
            linktypes.append(linktype)
            ts_divs.append(ts_res)
        elif btype == 6:  # Enhanced Packet Block(EPB)
            frame_num += 1
            # EPB: 인터페이스 id, 64비트 타임스탬프(상·하위), 캡처 길이, 원래 길이 다음 offset 28 부터 프레임 데이터.
            iface,ts_hi,ts_lo,caplen,origlen = struct.unpack_from(endian+'IIIII',raw,off+8)
            if iface >= len(linktypes): raise ValueError('Missing interface description')
            ts = ((ts_hi << 32) | ts_lo)/ts_divs[iface]
            data = raw[off+28:off+28+caplen]
            # 받은 캡처 파일은 Ethernet(linktype 1)이라 그것만 해석한다
            if linktypes[iface] == 1 and len(data) >= 14:
                ether = int.from_bytes(data[12:14], 'big')
                i=14
                # 802.1Q·802.1ad·QinQ 태그를 건너뛰어 실제 EtherType 을 찾는다.
                while ether in (0x8100, 0x88A8, 0x9100) and i+4<=len(data):
                    ether = int.from_bytes(data[i+2:i+4], 'big')
                    i+=4
                if ether == 0x0800 and len(data) >= i+20:
                    header_len = (data[i] & 0x0f)*4
                    total_len = int.from_bytes(data[i+2:i+4], 'big')
                    frag = int.from_bytes(data[i+6:i+8], 'big')
                    protocol = data[i+9]
                    # 첫 조각이 아닌 IP 조각은 TCP/UDP 헤더가 없으므로 버린다.
                    if header_len >= 20 and not (frag & 0x1FFF):
                        src = '.'.join(str(v) for v in data[i+12:i+16])
                        dst = '.'.join(str(v) for v in data[i+16:i+20])
                        ipdata=data[i+header_len:i+total_len]
                        if protocol == 6 and len(ipdata)>=20:
                            sport,dport,seq,ack = struct.unpack_from('!HHII',ipdata,0)
                            tcp_hlen=(ipdata[12]>>4)*4
                            if tcp_hlen>=20 and tcp_hlen<=len(ipdata):
                                flags=ipdata[13]
                                frames.append(Packet(Path(path).stem,frame_num,ts,src,dst,sport,dport,
                                                     'TCP',seq,ack,flags,ipdata[tcp_hlen:]))
                        elif protocol==17 and len(ipdata)>=8:
                            sport,dport,ulen = struct.unpack_from('!HHH',ipdata,0)
                            frames.append(Packet(Path(path).stem,frame_num,ts,src,dst,sport,dport,
                                                 'UDP',0,0,0,ipdata[8:ulen]))
        off += blen
    if off != len(raw): raise ValueError('Partial PCAPNG final block')
    return frames


def reassemble(frames):
    """reassemble 은 한 방향 흐름의 TCP payload 를 seq 별 바이트로 모아 연속 구간(span)과 빈 구간(gap)으로 돌려줍니다.
    재전송·순서 뒤바뀜을 바이트 단위로 걸러 내고, 같은 seq 에 다른 바이트가 오면 conflicts 로 세어 캡처 품질을 보이게 한다.
    반환: (seq → (바이트, 프레임, 시각), [(시작 seq, bytes)], [(gap 시작, gap 끝)], 중복 패킷 수, 중복 바이트 수, 충돌 바이트 수).
    seq 가 2^32 에서 감기는 경우는 다루지 않는다. 바이트마다 dict 항목을 만들어 큰 캡처에서는 메모리를 많이 쓴다.
    """
    positions = {}
    dup_packets=dup_bytes=conflicts=0
    for packet in sorted(frames, key=lambda p:p.frame):
        if not packet.payload: continue
        added=0
        # 먼저 온(프레임 번호가 작은) 바이트를 정답으로 두고, 뒤에 온 같은 seq 바이트는 중복으로 센다.
        for n,b in enumerate(packet.payload):
            seq=packet.seq+n
            existing=positions.get(seq)
            if existing is None:
                positions[seq]=(b,packet.frame,packet.time_s)
                added+=1
            else:
                dup_bytes+=1
                if existing[0]!=b: conflicts+=1
        if not added: dup_packets+=1
    spans=[];gaps=[]
    if positions:
        allseq=sorted(positions)
        start=prev=allseq[0]
        buff=bytearray([positions[start][0]])
        for seq in allseq[1:]:
            if seq!=prev+1:
                spans.append((start,bytes(buff)))
                gaps.append((prev+1,seq))
                start=seq
                buff=bytearray()
            buff.append(positions[seq][0]);prev=seq
        spans.append((start,bytes(buff)))
    return positions, spans, gaps, dup_packets, dup_bytes, conflicts


def c949(raw):
    """c949 는 NUL 앞까지의 바이트를 cp949 로 디코딩하고 깨진 바이트는 대체 문자로 바꿉니다.
    오프라인 분석은 한 메시지가 깨져도 멈추지 않고 전체를 보는 것이 목적이라 관대하게 읽는다(실시간은 strict_text).
    """
    return raw.split(b'\0',1)[0].decode('cp949',errors='replace')


def xor_all(raw):
    """xor_all 은 바이트열 전체를 XOR 한 1바이트 값을 돌려줍니다.
    가려진 C2S 메시지의 검사 바이트 후보를 비교하려고 출력에 남기는 것으로 보인다.
    """
    v=0
    for b in raw: v^=b
    return v


def uleb(raw,index):
    """uleb 는 raw[index:] 의 ULEB128 가변 길이 정수 하나를 읽어 (값, 다음 index) 를 돌려줍니다.
    id·좌표가 이 형식으로 실려 있다. 32비트 값까지만 보면 되므로 5바이트를 넘으면 형식 오류(ValueError)로 본다.
    비최소 인코딩은 여기서 검사하지 않는다(packet_monitor_core.position_updates 가 따로 검사한다).
    """
    val=0
    for shift in range(0,35,7):
        if index>=len(raw): raise ValueError('Truncated ULEB128')
        byte=raw[index];index+=1
        val |= (byte & 0x7f)<<shift
        if byte < 0x80: return val,index
    raise ValueError('ULEB128 exceeds five bytes')


def decode_message(raw, direction, port):
    """decode_message 는 길이 헤더가 확인된 메시지 하나를 (opcode 또는 None, 본문, 해석 dict) 로 해석합니다.
    여기 있는 해석은 초기에 확인한 최소 구조이고, packet_monitor_core.decode 가 모르는 S2C opcode 를 이 함수로 넘겨 받는다.
    S2C 8000 만 raw[3:7] 이 opcode(u32 LE)이고 본문은 raw[7:], 나머지는 opcode 없이 raw[2:] 가 본문이다.
    선언 길이 불일치·헤더 오류·잘린 레코드는 ValueError. complete=True 는 본문 전체를 설명했다는 뜻이다.
    """
    declared=int.from_bytes(raw[:2],'little')
    if declared!=len(raw):raise ValueError('Message length mismatch')
    if direction=='S2C' and port==8000:
        if len(raw)<7 or raw[2]!=0:raise ValueError('Invalid S2C header')
        opcode=int.from_bytes(raw[3:7],'little')
        body=raw[7:]
    else:
        opcode=None
        body=raw[2:]
    obj={}
    # 0x03EE 위치 갱신: 여기서는 id 만 ULEB128 이고 x·y·추가값을 각 1바이트로 읽는다.
    # 실시간 해석(packet_monitor_core.position_updates)은 x·y 도 가변 정수로 읽어 결과가 다를 수 있다.
    if opcode == 0x03EE:
        if not body:raise ValueError('Missing entity count')
        count=body[0];i=1;updates=[]
        for _ in range(count):
            ent,i=uleb(body,i)
            if i+3>len(body):raise ValueError('Truncated 03EE record')
            x,y,z=body[i:i+3];i+=3
            updates.append(dict(entity_id=ent,x_candidate=x,y_candidate=y,extra_byte=z))
        if i!=len(body):raise ValueError(f'03EE trailing {len(body)-i} bytes')
        obj=dict(kind='entity_position_updates',count=count,updates=updates,complete=True)
    # 0x03FD 75바이트: raw[11:15] 객체 id, raw[15:36] 이름, raw[36:51] 소속 후보(cp949).
    elif opcode == 0x03FD and len(raw)==75:
        ident=int.from_bytes(raw[11:15],'little')
        obj=dict(kind='entity_name_or_metadata',id_u32_candidate=ident,
                 id_low16=ident&65535,
                 name_cp949=c949(raw[15:36]),
                 affiliation_cp949_candidate=c949(raw[36:51]),
                 tail_raw_hex=raw[51:].hex(),complete=False)
    # 0x1F82 75바이트: 보낸이 20바이트, 채널 1바이트, 본문(cp949). 실시간 해석은 이 opcode 를 무시한다.
    elif opcode == 0x1F82 and len(raw)==75:
        obj=dict(kind='chat_candidate',sender_cp949=c949(raw[7:27]),
                 channel_byte_candidate=raw[27],text_cp949=c949(raw[28:]),
                 complete=False)
    elif opcode == 0x044C and len(raw)==11:
        ident=int.from_bytes(body,'little')
        obj=dict(kind='entity_id_candidate',id_u32=ident,id_low16=ident&65535,complete=True)
    elif opcode == 0x30B2 and len(raw)==15:
        obj=dict(kind='state_pair_candidate',u32_0=int.from_bytes(body[:4],'little'),
                 u32_1=int.from_bytes(body[4:8],'little'),complete=False)
    # C2S 8000 의 72+44k 바이트는 반복 블록 구조로만 표시한다(마스크 해제는 실시간 해석기가 한다).
    elif direction=='C2S' and port==8000 and len(raw)>=72 and (len(raw)-72)%44==0:
        obj=dict(kind='structured_repeated_template_candidate',
                 repeated_blocks=(len(raw)-28)//44,
                 fixed16_candidate=body[1:17].hex(),
                 xor_of_body=xor_all(body),complete=False)
    elif direction=='C2S' and port==8000 and len(raw)==12:
        obj=dict(kind='short_c2s_candidate',xor_of_body=xor_all(body),complete=False)
    else:
        obj=dict(kind='unknown',complete=False)
    return opcode,body,obj


def write_csv(path, rows, fields):
    """write_csv 는 dict 목록을 지정한 열 순서로 UTF-8 BOM CSV 파일에 씁니다.
    Windows Excel 에서 한글이 깨지지 않게 utf-8-sig 를 쓰고, 열에 없는 키는 무시한다.
    """
    with Path(path).open('w',newline='',encoding='utf-8-sig') as f:
        w=csv.DictWriter(f,fieldnames=fields,extrasaction='ignore')
        w.writeheader();w.writerows(rows)


def analyze(captures, output):
    """analyze 는 캡처 파일들을 읽어 게임 메시지를 재조립·해석하고 결과 파일들을 output 에 씁니다.
    캡처마다 프레임 선택 → 흐름별 재조립 → 길이 헤더로 메시지 분할 → decode_message → 엔티티 이름·위치 연결 순으로 진행한다.
    쓰는 파일: game_tcp_packets.csv, game_messages.csv/.jsonl, entity_positions.csv, entity_names.csv, opcode_summary.csv,
    tcp_stats.csv, parse_issues.csv, summary.json. 반환: (메시지 행, 연결 통계, 문제 목록).
    """
    output=Path(output);output.mkdir(parents=True,exist_ok=True)
    packet_rows=[];msg_rows=[];msgjson=[];issues=[];conns=[];metadata={}
    all_updates=[];all_names=[]
    for path in captures:
        ps=read_pcapng(path)
        label=Path(path).stem
        t0=ps[0].time_s if ps else 0.0
        selected=[p for p in ps if p.proto=='TCP' and ((p.src==SERVER and p.sport in GAME_PORTS) or (p.dst==SERVER and p.dport in GAME_PORTS))]
        metadata[label]={'selected_game_frames':len(selected),'all_parsed_ip_frames':len(ps),
                         'duration_seconds':round(ps[-1].time_s-t0,6) if ps else None}
        for p in selected:
            direction='S2C' if p.src==SERVER else 'C2S'
            port=p.sport if direction=='S2C' else p.dport
            packet_rows.append(dict(capture=label,frame=p.frame,relative_time_s=round(p.time_s-t0,9),
                direction=direction,server_port=port,src=p.src,sport=p.sport,dst=p.dst,dport=p.dport,
                seq=p.seq,ack=p.ack,flags=f'0x{p.flags:02X}',payload_len=len(p.payload),payload_hex=p.payload.hex()))
        # 흐름 키: (방향, 서버 포트, 출발 주소·포트, 도착 주소·포트). 연결마다 따로 재조립한다.
        flows=defaultdict(list)
        for p in selected:
            direction='S2C' if p.src==SERVER else 'C2S'
            port=p.sport if direction=='S2C' else p.dport
            flows[(direction,port,p.src,p.sport,p.dst,p.dport)].append(p)
        for flow,fp in sorted(flows.items()):
            direction,port,src,sport,dst,dport=flow
            positions,spans,gaps,duplicates,dup_bytes,conflicts=reassemble(fp)
            conns.append(dict(capture=label,direction=direction,server_port=port,src=src,sport=sport,dst=dst,dport=dport,
                tcp_frames=len(fp),data_frames=sum(bool(p.payload) for p in fp),
                observed_payload_bytes=sum(len(p.payload) for p in fp),unique_tcp_bytes=len(positions),
                duplicate_data_frames=duplicates,duplicate_bytes=dup_bytes,
                conflicting_overlap_bytes=conflicts,tcp_gaps=len(gaps),span_count=len(spans)))
            for gap in gaps:
                issues.append(dict(capture=label,direction=direction,server_port=port,issue='tcp_gap',seq=gap[0],detail=f'end={gap[1]}'))
            # 연속 구간 안에서만 메시지를 나눈다. gap 을 넘어서는 메시지 경계를 믿을 수 없기 때문이다.
            for span_i,(base,data) in enumerate(spans):
                off=0
                while off<len(data):
                    minheader=7 if direction=='S2C' and port==8000 else 2
                    if off+minheader>len(data):
                        issues.append(dict(capture=label,direction=direction,server_port=port,issue='incomplete_header',seq=base+off,detail=f'remaining={len(data)-off}'))
                        break
                    n=int.from_bytes(data[off:off+2],'little')
                    # 경계가 어긋나면 이 구간의 나머지는 해석하지 않고 문제로만 남긴다.
                    if n<minheader or off+n>len(data) or (direction=='S2C' and port==8000 and data[off+2]!=0):
                        issues.append(dict(capture=label,direction=direction,server_port=port,issue='invalid_or_incomplete_length',seq=base+off,detail=f'declared={n} remaining={len(data)-off}'))
                        break
                    raw=data[off:off+n]
                    try:
                        opcode,body,decoded=decode_message(raw,direction,port)
                    except ValueError as ex:
                        issues.append(dict(capture=label,direction=direction,server_port=port,issue='decode_error',seq=base+off,detail=str(ex)))
                        opcode=None;body=raw[2:];decoded={'kind':'decode_error','error':str(ex),'complete':False}
                    frame=positions[base+off][1];reltime=positions[base+off][2]-t0
                    item=dict(capture=label,direction=direction,server_port=port,
                        frame_first_byte=frame,time_relative_s=round(reltime,9),
                        tcp_seq=base+off,declared_length=n,
                        opcode=f'0x{opcode:04X}' if opcode is not None else '',
                        body_length=len(body),body_hex=body.hex(),raw_hex=raw.hex(),
                        decoded_kind=decoded['kind'],decoded_json=json.dumps(decoded,ensure_ascii=False,sort_keys=True))
                    msg_rows.append(item)
                    msgjson.append({'capture':label,'direction':direction,'server_port':port,'frame_first_byte':frame,
                        'time_relative_s':round(reltime,9),'tcp_seq':base+off,'declared_length':n,
                        'opcode':item['opcode'] or None,'body_hex':body.hex(),'raw_hex':raw.hex(),'decoded':decoded})
                    if decoded['kind']=='entity_position_updates':
                        for u in decoded['updates']:
                            all_updates.append({'capture':label,'frame':frame,'time_relative_s':round(reltime,6),**u})
                    if decoded['kind']=='entity_name_or_metadata':
                        all_names.append({'capture':label,'frame':frame,'time_relative_s':round(reltime,6),
                                          'entity_id':decoded['id_low16'],'full_u32_candidate':decoded['id_u32_candidate'],
                                          'name':decoded['name_cp949'],'affiliation_candidate':decoded['affiliation_cp949_candidate']})
                    off+=n
    name_map={}
    # 같은 캡처 안의 메시지끼리만 잇는다. 게임을 다시 시작하면 같은 ID 가 재사용될 수 있다.
    for n in all_names:name_map[(n['capture'],n['entity_id'])]=n['name']
    movement=[]
    for u in all_updates:
        row=dict(u)
        row['name_candidate']=name_map.get((u['capture'],u['entity_id']),'')
        movement.append(row)
    opgroup=defaultdict(list)
    for row in msg_rows:opgroup[(row['capture'],row['direction'],row['server_port'],row['opcode'])].append(row)
    opcode_rows=[]
    for (capture,direction,port,opcode),subset in sorted(opgroup.items()):
        opcode_rows.append(dict(capture=capture,direction=direction,server_port=port,
            opcode=opcode or '(unidentified)',count=len(subset),
            lengths=','.join(str(x) for x in sorted({int(r['declared_length']) for r in subset}))))

    write_csv(output/'game_tcp_packets.csv',packet_rows,
              ['capture','frame','relative_time_s','direction','server_port','src','sport','dst','dport','seq','ack','flags','payload_len','payload_hex'])
    write_csv(output/'game_messages.csv',msg_rows,
              ['capture','direction','server_port','frame_first_byte','time_relative_s','tcp_seq','declared_length','opcode','body_length','body_hex','raw_hex','decoded_kind','decoded_json'])
    with (output/'game_messages.jsonl').open('w',encoding='utf-8') as f:
        for m in msgjson: f.write(json.dumps(m,ensure_ascii=False)+'\n')
    write_csv(output/'entity_positions.csv',movement,
              ['capture','frame','time_relative_s','entity_id','x_candidate','y_candidate','extra_byte','name_candidate'])
    write_csv(output/'entity_names.csv',all_names,
              ['capture','frame','time_relative_s','entity_id','full_u32_candidate','name','affiliation_candidate'])
    write_csv(output/'opcode_summary.csv',opcode_rows,
              ['capture','direction','server_port','opcode','count','lengths'])
    write_csv(output/'tcp_stats.csv',conns,
              ['capture','direction','server_port','src','sport','dst','dport','tcp_frames','data_frames','observed_payload_bytes','unique_tcp_bytes','duplicate_data_frames','duplicate_bytes','conflicting_overlap_bytes','tcp_gaps','span_count'])
    write_csv(output/'parse_issues.csv',issues,
              ['capture','direction','server_port','issue','seq','detail'])
    with (output/'summary.json').open('w',encoding='utf-8') as f:
        json.dump(dict(captures=metadata,game_tcp_frames=len(packet_rows),game_messages=len(msg_rows),
                       entity_position_records=len(movement),parse_issues=len(issues),
                       messages_by_capture_direction={f'{cap}/{d}':c for (cap,d),c in Counter((x['capture'],x['direction']) for x in msg_rows).items()}),f,ensure_ascii=False,indent=2)
    print(f'Wrote {len(msg_rows)} messages, {len(packet_rows)} TCP frames, {len(movement)} entity updates, {len(issues)} parse issues to {output}')
    for label in metadata:
        print(label,'S2C',sum(x['capture']==label and x['direction']=='S2C' and x['server_port']==8000 for x in msg_rows),
              'C2S',sum(x['capture']==label and x['direction']=='C2S' and x['server_port']==8000 for x in msg_rows),
              'port4011',sum(x['capture']==label and x['server_port']==4011 for x in msg_rows))
    return msg_rows,conns,issues

# 명령줄 실행: 대기·이동 두 캡처를 함께 분석한다(두 상황의 메시지 차이를 보려는 실험 구성으로 보인다).
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--idle',type=Path,required=True)
    p.add_argument('--move',type=Path,required=True)
    p.add_argument('--out',type=Path,required=True)
    a=p.parse_args()
    analyze([a.idle,a.move],a.out)
