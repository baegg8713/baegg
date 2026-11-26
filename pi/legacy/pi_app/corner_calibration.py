"""회차마다 따로 시작하는 "좌상단 이동" 기록을 모으고, 사용자가 요청할 때 그 기록으로 화면 매핑을 보정합니다.

계층: 해석·판단(보정 기록) + 순수 계산(apply). DecisionRuntime 이 begin/finish/cancel/apply 를 UI 버튼에서,
observe 를 패킷 레코드마다, tick 을 Tk 폴링마다 부릅니다. 결과는 mapping.ScreenMapping 의 samples·계수로 들어갑니다.
화면 기준: 내 캐릭터 화면 위치 (960,540), 레터박스를 뺀 게임 좌상단 (240,0).
도착 후 수신한 좌표로 목적지를 추정할 뿐, 게임이 클릭 목적지를 확인해 준 값(ACK)은 아닙니다.
"""
import json
import math
import statistics
from pathlib import Path


class CornerCalibration:
    """CornerCalibration 은 진행 중인 기록 한 건(pending)과 완료된 기록 목록(records)을 관리합니다.
    사용자가 (240,0) 을 우클릭하면 캐릭터가 화면 이동량 (-720,-540) 만큼에 해당하는 게임 좌표로 걷는다는 점을 이용해 배율을 추정합니다.
    기록 시작 버튼을 누른 동안의 이동만 모으고, 재배치 이동은 기록하지 않아 표본이 서로 독립이 되게 합니다.
    시각 인자 now 와 own.seen 은 모두 unix 초(time.time() / 패킷 캡처 시각)입니다.
    """

    def __init__(self, viewport=(240,0,1680,1080)):
        """__init__ 은 빈 기록 목록과 안내 문구로 시작합니다.
        viewport 는 apply 때 매핑에 복사되어, 보정과 클릭 허용 영역이 같은 레터박스 기준을 쓰게 합니다.
        """
        self.viewport = list(viewport)
        self.records = []
        self.pending = None
        self.message = '좌상단 기록하기를 누른 뒤 (240,0)을 한 번 우클릭하세요.'

    @property
    def active(self):
        """active 는 기록 한 건이 진행 중인지를 돌려줍니다.
        진행 중에는 DecisionRuntime 이 자동 우클릭·수동 시퀀스를 막아 기록 중 이동이 섞이지 않게 합니다.
        """
        return self.pending is not None

    def begin(self, world, now):
        """begin 은 현재 내 캐릭터 게임 좌표를 출발점으로 기록 한 건을 시작합니다.
        전투·대기 중에는 필드 좌표계가 아니므로 거부하고, 내 좌표가 없으면 출발점을 정할 수 없어 거부합니다.
        start_seen 은 출발 좌표를 받은 시각으로, finish 에서 "시작 후 새 좌표를 받았는지"를 판단하는 기준입니다.
        """
        if self.pending:
            raise ValueError('현재 이동 기록을 완료하거나 취소하세요.')
        own = world.entities.get(world.player)
        if not own or own.x is None or own.y is None:
            raise ValueError('캐릭터 좌표가 필요합니다.')
        if world.battle or world.waiting_since is not None:
            raise ValueError('필드에서 기록하세요.')
        # armed: 기록 시작 시각, clicked: C2S 이동 요청을 본 시각(정보용), changed/moved: 마지막 좌표 변화,
        # updates: 시작 후 받은 내 좌표 S2C 갱신 횟수(UI 표시용).
        self.pending = dict(start=[own.x,own.y],last=[own.x,own.y],armed=now,
                            clicked=None,changed=now,moved=False,player=world.player,
                            start_seen=own.seen,last_seen=own.seen,updates=0)
        self.message = f'출발 좌표 ({own.x},{own.y}) 기록. 게임 좌상단 (240,0)을 한 번 우클릭하세요.'

    def cancel(self, message='현재 기록 취소 · 저장된 기록은 유지됩니다.'):
        """cancel 은 진행 중인 기록만 버리고 완료된 기록은 그대로 둡니다.
        전투·맵 변경·캡처 중지처럼 이번 표본이 오염된 경우에 쓰며, 사유를 message 로 UI 에 보여 줍니다.
        """
        self.pending = None
        self.message = message

    def observe(self, record, world, now):
        """observe 는 패킷 레코드 하나를 보고 진행 중 기록의 마지막 내 좌표·갱신 횟수를 갱신합니다.
        world 는 이미 이 레코드를 반영한 상태입니다(DecisionRuntime.apply_record 가 state.apply 뒤에 호출). Tk 스레드에서 불립니다.
        캐릭터가 바뀌면 다른 캐릭터의 이동을 섞지 않도록 기록을 취소합니다.
        """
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
            # 기록 시작 전에 보낸 이동 요청이나 다른 서버로 간 패킷은 이번 클릭이 아니다.
            if record.get('dst') != world.server_ip or record['unix_s'] < pending['armed']:
                return
            # clicked 는 저장만 하고 판단에는 쓰지 않는다(C2S 가 누락돼도 기록이 진행되어야 하므로).
            pending['clicked'] = record['unix_s']
        # 서버가 보낸 내 위치(S2C)가 기준이다. C2S 이동 요청이 캡처·해석됐는지, 큐에서 먼저 왔는지와 무관하다.
        # own.seen 이 마지막으로 본 값보다 커야 새 좌표 수신으로 센다(같은 레코드의 중복 반영 방지).
        if record.get('direction') == 'S2C' and own.seen >= pending['armed'] and own.seen > pending['last_seen']:
            pending['last_seen'] = own.seen
            pending['updates'] += 1
            current = [own.x,own.y]
            if current != pending['last']:
                pending.update(last=current,changed=now,moved=True)

    def tick(self, world, now):
        """tick 은 Tk 폴링마다 진행 중 기록의 상태 문구를 갱신하고, 전투·캐릭터 변경이면 기록을 취소합니다.
        도착 자동 판정은 하지 않습니다(README: 사용자가 "이동 종료"를 누름). 벽에 막힌 도착 등을 자동으로 저장하지 않으려는 결정입니다.
        반환값은 항상 False 입니다(호출자는 쓰지 않음).
        """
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
        """finish 는 현재 내 좌표를 종료점으로 하여 기록 한 건을 완료 목록에 더하고 True 를 돌려줍니다.
        종료 좌표는 반드시 같은 캐릭터가 시작 후 새로 받은 좌표여야 하며, 다른 유저·몬스터 좌표로 대신하지 않습니다.
        시작 후 갱신이 없거나 출발과 같은 좌표면 실제 이동을 못 받은 것이므로 ValueError 로 저장을 거부합니다.
        """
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
        # screen_start·screen_target 은 이 기록이 어떤 화면 기준으로 모였는지 남겨, load 가 기준이 다른 옛 기록을 거부하게 한다.
        self.records.append(dict(start=list(pending['start']),end=end,
                                 screen_start=[960,540],screen_target=[240,0],recorded_at=now,
                                 end_seen=own.seen,finish_source='manual'))
        self.pending = None
        self.message = f'{len(self.records)}개 저장됨. 원하는 위치로 이동한 뒤 기록하기를 다시 누르세요.'
        return True

    def apply(self, mapping):
        """apply 는 완료 기록들로 등각 투영 배율을 추정해 mapping 의 samples 를 만들고 fit 합니다.
        한 회차는 벽·맵 경계에 막히면 틀리므로, 회차별 배율의 중앙값을 쓰고 25% 넘게 벗어난 회차가 있으면 보정 자체를 거부합니다.
        모든 회차가 같은 방향으로 틀린(일관된) 오차는 검출하지 못합니다.
        투영: 게임 (dx,dy) → 화면 (sx·(dx-dy), sy·(dx+dy)). 좌상단 클릭은 화면 이동 (-720,-540) 이므로 sx=-720/u, sy=-540/v 입니다.
        """
        if self.pending:
            raise ValueError('현재 이동 기록을 완료하거나 취소하세요.')
        if len(self.records)<3:
            raise ValueError('서로 다른 출발 위치에서 이동 기록을 3개 이상 수집하세요.')
        scales = []
        for record in self.records:
            dx = record['end'][0]-record['start'][0]
            dy = record['end'][1]-record['start'][1]
            # 등각 투영 축: u 는 화면 가로, v 는 화면 세로 방향 성분(기존 시각화와 같은 (dx-dy, dx+dy)).
            u,v = dx-dy,dx+dy
            if abs(u)<1 or abs(v)<1:
                raise ValueError('이동량이 부족한 기록이 있습니다. 해당 기록을 삭제하세요.')
            # -720 = 240-960, -540 = 0-540: 캐릭터(960,540)에서 게임 좌상단(240,0)까지의 화면 이동량.
            sx,sy = -720/u,-540/v
            # 1000 은 게임 좌표 1당 화면 1000px 을 넘는 비현실적 배율을 걸러 내는 상한이다.
            if not all(math.isfinite(s) and 0<abs(s)<1000 for s in (sx,sy)):
                raise ValueError('좌상단 방향과 맞지 않는 기록이 있습니다. 해당 기록을 삭제하세요.')
            scales.append((sx,sy))
        sx = statistics.median(s[0] for s in scales)
        sy = statistics.median(s[1] for s in scales)
        # 기록 수가 짝수이고 부호가 반대인 배율이 섞이면 중앙값이 0 근처가 된다.
        if abs(sx)<1e-9 or abs(sy)<1e-9:
            raise ValueError('기록들의 이동 방향이 서로 반대입니다. 잘못된 기록을 삭제하세요.')
        if any(abs(x-sx)/abs(sx)>.25 or abs(y-sy)/abs(sy)>.25 for x,y in scales):
            raise ValueError('기록별 이동량 차이가 큽니다. 벽/맵 경계에 막힌 기록을 삭제하세요.')
        # 합성 기준점 3개: 원점, 게임 (1,0)(u=1,v=1), 게임 (0,1)(u=-1,v=1). 이 셋으로 아핀 계수가 정확히 정해진다.
        mapping.samples = [[0,0,960,540],[1,0,960+sx,540+sy],[0,1,960-sx,540+sy]]
        mapping.viewport = list(self.viewport)
        mapping.fit()
        mapping.method = 'corner_estimate'

    def save(self, path):
        """save 는 완료 기록 목록을 JSON 으로 path 에 씁니다.
        재실행 후에도 모은 기록을 이어서 쓰려고 기록이 바뀔 때마다 저장합니다(DecisionRuntime·UI 가 호출).
        """
        Path(path).write_text(json.dumps(self.records,ensure_ascii=False,indent=2),encoding='utf-8')

    def load(self, path):
        """load 는 저장된 기록을 읽어 형식을 검사한 뒤 records 를 바꿉니다.
        손상되었거나 화면 기준((960,540)→(240,0))이 다른 기록으로 보정하면 클릭 위치가 틀어지므로 하나라도 틀리면 전부 거부합니다.
        좌표는 유한한 int/float 2개여야 합니다(bool 은 type 비교로 제외). 키가 없으면 KeyError 가 그대로 올라갑니다.
        """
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
