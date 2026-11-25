#!/usr/bin/env python3
"""Offline, passive Gersang PCAPNG decoder (standard library only).

Reassembles the selected game TCP connections using raw sequence numbers,
removes retransmissions, and decodes experimentally verified message structures.
Preserves unknown bytes; does not decrypt encrypted payloads.

Tested with Wireshark PCAPNG captures with Ethernet/IPv4/TCP.
Examples:
  py -3 gersang_pcap_offline_decoder.py --idle idle_wifi.pcapng --move move_wifi.pcapng --out decoded

This is reverse engineering of observed traffic, not an official protocol spec.
"""
import argparse
import csv
import json
import struct
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path

SERVER = '211.233.83.84'
GAME_PORTS = {8000, 4011}

@dataclass
class Packet:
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
    raw = Path(path).read_bytes()
    off = 0
    frames = []
    ts_divs = []
    linktypes = []
    frame_num = 0
    endian = '<'
    while off + 12 <= len(raw):
        btype, blen = struct.unpack_from(endian + 'II', raw, off)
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
        if struct.unpack_from(endian+'I',raw,off+blen-4)[0] != blen:
            raise ValueError(f'PCAPNG block trailer invalid at {off}')
        if btype == 1:  # Interface description
            linktype = struct.unpack_from(endian+'H',raw,off+8)[0]
            ts_res = 1_000_000
            k = off+16
            while k+4 <= off+blen-4:
                code,length = struct.unpack_from(endian+'HH',raw,k)
                k += 4
                if code == 0: break
                if code == 9 and length:
                    n = raw[k]
                    ts_res = 10**n if n < 128 else 2**(n-128)
                k += ((length+3)//4)*4
            linktypes.append(linktype)
            ts_divs.append(ts_res)
        elif btype == 6:  # Enhanced packet
            frame_num += 1
            iface,ts_hi,ts_lo,caplen,origlen = struct.unpack_from(endian+'IIIII',raw,off+8)
            if iface >= len(linktypes): raise ValueError('Missing interface description')
            ts = ((ts_hi << 32) | ts_lo)/ts_divs[iface]
            data = raw[off+28:off+28+caplen]
            # The supplied files use Ethernet (linktype 1)
            if linktypes[iface] == 1 and len(data) >= 14:
                ether = int.from_bytes(data[12:14], 'big')
                i=14
                while ether in (0x8100, 0x88A8, 0x9100) and i+4<=len(data):
                    ether = int.from_bytes(data[i+2:i+4], 'big')
                    i+=4
                if ether == 0x0800 and len(data) >= i+20:
                    header_len = (data[i] & 0x0f)*4
                    total_len = int.from_bytes(data[i+2:i+4], 'big')
                    frag = int.from_bytes(data[i+6:i+8], 'big')
                    protocol = data[i+9]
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
    positions = {}
    dup_packets=dup_bytes=conflicts=0
    for packet in sorted(frames, key=lambda p:p.frame):
        if not packet.payload: continue
        added=0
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
    return raw.split(b'\0',1)[0].decode('cp949',errors='replace')


def xor_all(raw):
    v=0
    for b in raw: v^=b
    return v


def uleb(raw,index):
    val=0
    for shift in range(0,35,7):
        if index>=len(raw): raise ValueError('Truncated ULEB128')
        byte=raw[index];index+=1
        val |= (byte & 0x7f)<<shift
        if byte < 0x80: return val,index
    raise ValueError('ULEB128 exceeds five bytes')


def decode_message(raw, direction, port):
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
    elif opcode == 0x03FD and len(raw)==75:
        ident=int.from_bytes(raw[11:15],'little')
        obj=dict(kind='entity_name_or_metadata',id_u32_candidate=ident,
                 id_low16=ident&65535,
                 name_cp949=c949(raw[15:36]),
                 affiliation_cp949_candidate=c949(raw[36:51]),
                 tail_raw_hex=raw[51:].hex(),complete=False)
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
    with Path(path).open('w',newline='',encoding='utf-8-sig') as f:
        w=csv.DictWriter(f,fieldnames=fields,extrasaction='ignore')
        w.writeheader();w.writerows(rows)


def analyze(captures, output):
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
            for span_i,(base,data) in enumerate(spans):
                off=0
                while off<len(data):
                    minheader=7 if direction=='S2C' and port==8000 else 2
                    if off+minheader>len(data):
                        issues.append(dict(capture=label,direction=direction,server_port=port,issue='incomplete_header',seq=base+off,detail=f'remaining={len(data)-off}'))
                        break
                    n=int.from_bytes(data[off:off+2],'little')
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
    # Only link messages within the same capture; ID can be reused after a game restart.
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

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--idle',type=Path,required=True)
    p.add_argument('--move',type=Path,required=True)
    p.add_argument('--out',type=Path,required=True)
    a=p.parse_args()
    analyze([a.idle,a.move],a.out)
