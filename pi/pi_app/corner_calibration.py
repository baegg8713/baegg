"""Individually armed movement records, then explicit calibration.
Player screen position (960,540), letterboxed game corner (240,0).
Settled movement coordinates estimate a destination, not a game ACK.
"""
import json
import math
import statistics
from pathlib import Path


class CornerCalibration:
    def __init__(self, viewport=(240,0,1680,1080)):
        self.viewport = list(viewport)
        self.records = []
        self.pending = None
        self.message = '좌상단 기록하기를 누른 뒤 (240,0)을 한 번 우클릭하세요.'

    @property
    def active(self):
        return self.pending is not None

    def begin(self, world, now):
        if self.pending:
            raise ValueError('현재 이동 기록을 완료하거나 취소하세요.')
        own = world.entities.get(world.player)
        if not own or own.x is None or own.y is None:
            raise ValueError('캐릭터 좌표가 필요합니다.')
        if world.battle or world.waiting_since is not None:
            raise ValueError('필드에서 기록하세요.')
        self.pending = dict(start=[own.x,own.y],last=[own.x,own.y],armed=now,
                            clicked=None,changed=now,moved=False,player=world.player,
                            start_seen=own.seen,last_seen=own.seen,updates=0)
        self.message = f'출발 좌표 ({own.x},{own.y}) 기록. 게임 좌상단 (240,0)을 한 번 우클릭하세요.'

    def cancel(self, message='현재 기록 취소 · 저장된 기록은 유지됩니다.'):
        self.pending = None
        self.message = message

    def observe(self, record, world, now):
        pending = self.pending
        if not pending:
            return
        fields = record.get('decoded') or {}
        own = world.entities.get(world.player)
        if not own or own.x is None or own.y is None:
            return
        if world.player != pending['player']:
            self.cancel('캐릭터 변경으로 현재 기록 취소')
            return
        if fields.get('kind') == 'client_movement_candidate' and record.get('direction') == 'C2S':
            if record.get('dst') != world.server_ip or record['unix_s'] < pending['armed']:
                return
            pending['clicked'] = record['unix_s']
        # S2C own-position updates are authoritative, independent of whether
        # a C2S movement marker was captured/decoded or arrived first in queue.
        if record.get('direction') == 'S2C' and own.seen >= pending['armed'] and own.seen > pending['last_seen']:
            pending['last_seen'] = own.seen
            pending['updates'] += 1
            current = [own.x,own.y]
            if current != pending['last']:
                pending.update(last=current,changed=now,moved=True)

    def tick(self, world, now):
        pending = self.pending
        if not pending:
            return False
        if world.battle or world.waiting_since is not None:
            self.cancel('전투 신호로 현재 기록 취소 · 기존 기록 유지')
            return False
        own = world.entities.get(world.player)
        if world.player != pending['player']:
            self.cancel('캐릭터 변경으로 현재 기록 취소')
        elif not own or own.x is None or own.y is None:
            self.message = f'내 객체 {pending["player"]}의 좌표를 찾지 못했습니다. 이동 종료로 저장할 수 없습니다.'
        else:
            age = max(0,now-own.seen)
            self.message = (f'내 ID {pending["player"]} · 출발 {tuple(pending["start"])} → 현재 ({own.x},{own.y})'
                            f' · 내 좌표 수신 {pending["updates"]}회 · 마지막 좌표 {age:.1f}초 전'
                            + (' · 도착했다면 이동 종료를 누르세요.' if pending['moved'] else ' · 출발 후 내 좌표 변화가 수신되지 않았습니다.'))
        return False

    def finish(self, world, now):
        pending = self.pending
        if not pending:
            raise ValueError('좌상단 기록하기를 먼저 누르세요.')
        if world.player != pending['player']:
            raise ValueError('기록 시작 때와 캐릭터가 다릅니다. 현재 기록을 취소하세요.')
        if world.battle or world.waiting_since is not None:
            raise ValueError('전투 상태에서는 이동 기록을 종료할 수 없습니다.')
        own = world.entities.get(world.player)
        if not own or own.x is None or own.y is None:
            raise ValueError(f'내 객체 ID {world.player}의 좌표를 찾지 못했습니다.')
        if own.seen < pending['armed'] or own.seen <= pending['start_seen']:
            raise ValueError('기록 시작 후 내 좌표가 새로 수신되지 않았습니다. 다른 객체 좌표로 대신 저장하지 않습니다.')
        end = [own.x,own.y]
        if end == pending['start']:
            raise ValueError('출발 좌표와 종료 좌표가 같습니다. 실제 이동 좌표가 수신됐는지 확인하세요.')
        self.records.append(dict(start=list(pending['start']),end=end,
                                 screen_start=[960,540],screen_target=[240,0],recorded_at=now,
                                 end_seen=own.seen,finish_source='manual'))
        self.pending = None
        self.message = f'{len(self.records)}개 저장됨. 원하는 위치로 이동한 뒤 기록하기를 다시 누르세요.'
        return True

    def apply(self, mapping):
        if self.pending:
            raise ValueError('현재 이동 기록을 완료하거나 취소하세요.')
        if len(self.records)<3:
            raise ValueError('서로 다른 출발 위치에서 이동 기록을 3개 이상 수집하세요.')
        scales = []
        for record in self.records:
            dx = record['end'][0]-record['start'][0]
            dy = record['end'][1]-record['start'][1]
            u,v = dx-dy,dx+dy
            if abs(u)<1 or abs(v)<1:
                raise ValueError('이동량이 부족한 기록이 있습니다. 해당 기록을 삭제하세요.')
            sx,sy = -720/u,-540/v
            if not all(math.isfinite(s) and 0<abs(s)<1000 for s in (sx,sy)):
                raise ValueError('좌상단 방향과 맞지 않는 기록이 있습니다. 해당 기록을 삭제하세요.')
            scales.append((sx,sy))
        sx = statistics.median(s[0] for s in scales)
        sy = statistics.median(s[1] for s in scales)
        if abs(sx)<1e-9 or abs(sy)<1e-9:
            raise ValueError('기록들의 이동 방향이 서로 반대입니다. 잘못된 기록을 삭제하세요.')
        if any(abs(x-sx)/abs(sx)>.25 or abs(y-sy)/abs(sy)>.25 for x,y in scales):
            raise ValueError('기록별 이동량 차이가 큽니다. 벽/맵 경계에 막힌 기록을 삭제하세요.')
        mapping.samples = [[0,0,960,540],[1,0,960+sx,540+sy],[0,1,960-sx,540+sy]]
        mapping.viewport = list(self.viewport)
        mapping.fit()
        mapping.method = 'corner_estimate'

    def save(self, path):
        Path(path).write_text(json.dumps(self.records,ensure_ascii=False,indent=2),encoding='utf-8')

    def load(self, path):
        records = json.loads(Path(path).read_text(encoding='utf-8'))
        if not isinstance(records,list):
            raise ValueError('이동 기록 파일 형식 오류')
        for record in records:
            for key in ('start','end'):
                values = record[key]
                if len(values)!=2 or not all(type(v) in (int,float) and math.isfinite(v) for v in values):
                    raise ValueError('이동 기록 좌표 형식 오류')
            if record.get('screen_start') != [960,540] or record.get('screen_target') != [240,0]:
                raise ValueError('기록의 화면 좌표가 현재 설정과 다릅니다.')
        self.records = records
