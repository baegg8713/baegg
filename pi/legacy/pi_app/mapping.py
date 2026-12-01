"""보정한 "내 캐릭터 기준 게임 좌표 → 노트북 물리 화면 픽셀" 아핀 변환입니다.

계층: 순수 계산(+설정 파일 저장). 상태는 보정 계수와 출력 Y 보정값뿐입니다.
부르는 쪽: decision.DecisionRuntime(불러오기·저장·미리보기·객체 목록), hunting.Hunter(click_target 으로 우클릭 좌표 계산),
corner_calibration.CornerCalibration.apply(samples 를 채우고 fit 호출).
화면 좌표계: 1920×1080 단일 모니터, 배율 100%, 내 캐릭터는 항상 화면 중앙 (960,540), 게임 표시 영역은 레터박스를 뺀 (240,0)~(1680,1080).
"""
from dataclasses import dataclass, field, asdict
import json
import math
from pathlib import Path

# MONSTER_CLICK_BOUNDS 는 자동 우클릭 최종 좌표가 들어가야 하는 노트북 픽셀 범위(left, top, right, bottom, 양끝 포함)입니다.
# 게임 영역 가장자리에는 UI(미니맵·채팅·메뉴)가 겹쳐 있어 그 위를 우클릭하면 몬스터 대신 UI 를 누르게 되므로 안쪽으로 좁혔습니다.
# 왼쪽은 초상화 열(x 246~366)을 누르지 않도록 오른쪽 끝에서 여유 34px 를 더 둔 400 이다(C++ kMonsterClickBounds 와 같다).
MONSTER_CLICK_BOUNDS = (400, 75, 1600, 890)


def solve(matrix, values):
    """solve 는 3×3 연립방정식 matrix·c = values 를 부분 피벗 가우스-조르당 소거로 풀어 c 를 돌려줍니다.
    numpy 없이(시스템 파이썬만으로) 최소제곱 정규방정식을 풀려고 직접 구현했습니다.
    피벗이 1e-9 보다 작으면 기준점이 한 직선 위에 있다는 뜻이라 ValueError 를 냅니다.
    """
    # 첨가 행렬 [A | b] 를 만든다.
    rows = [list(map(float, row)) + [float(value)] for row, value in zip(matrix, values)]
    for col in range(3):
        # 절댓값이 가장 큰 행을 피벗으로 올려 수치 오차를 줄인다.
        pivot = max(range(col, 3), key=lambda r: abs(rows[r][col]))
        rows[col], rows[pivot] = rows[pivot], rows[col]
        divisor = rows[col][col]
        if abs(divisor) < 1e-9:
            raise ValueError('기준점이 일직선입니다. 서로 다른 방향에서 3개 이상 지정하세요.')
        rows[col] = [v / divisor for v in rows[col]]
        for r in range(3):
            if r != col:
                factor = rows[r][col]
                rows[r] = [a - factor*b for a, b in zip(rows[r], rows[col])]
    return tuple(row[3] for row in rows)


@dataclass
class ScreenMapping:
    """ScreenMapping 은 게임 좌표 차이를 노트북 화면 픽셀로 바꾸는 보정 계수와 출력 설정을 담습니다.
    필드 그대로 mapping.json 에 저장·복원하므로(asdict / cls(**json)) 필드 이름을 바꾸면 기존 설정 파일을 읽지 못합니다.
    samples 의 각 항목은 [게임 dx, 게임 dy, 화면 x, 화면 y] 이고, x_coeff·y_coeff 는 (dx 계수, dy 계수, 절편) 입니다.
    """
    width: int = 1920
    height: int = 1080
    # 자동 우클릭 출력에만 더하는 Y 픽셀 보정(음수=위). 몬스터 발밑이 아니라 몸통을 누르려는 값으로 보인다(README: 관찰값 -60~-100).
    y_offset: float = -80.0
    # 클릭할 수 있는 노트북 게임 표시 영역(left, top, right, bottom; right·bottom 제외). 좌우 240px 은 검은 레터박스다.
    viewport: list = field(default_factory=lambda: [240, 0, 1680, 1080])
    x_coeff: tuple | None = None
    y_coeff: tuple | None = None
    samples: list = field(default_factory=list)
    max_error: float | None = None
    # 보정 방식 표시. CornerCalibration.apply 가 'corner_estimate' 로 바꾼다(UI 의 "좌상단 이동 기반 추정" 표시).
    method: str = 'anchors'
    offset_unit: str = 'screen_pixels'

    def fit(self):
        """fit 은 samples 로 화면 x·y 각각의 아핀 계수를 최소제곱으로 구해 x_coeff·y_coeff·max_error 에 넣습니다.
        기준점이 3개를 넘으면 정확히 지나는 해가 없으므로 정규방정식(AᵀA c = Aᵀb)으로 오차 제곱합이 최소인 계수를 고릅니다.
        실패하면 계수를 None 으로 비워 둬, 반쯤 갱신된 계수로 클릭하지 않게 합니다. max_error 는 기준점 최대 잔차(화면 픽셀)입니다.
        """
        self.x_coeff = self.y_coeff = None
        if len(self.samples) < 3:
            raise ValueError('기준점이 3개 이상 필요합니다.')
        vectors = [[s[0], s[1], 1] for s in self.samples]
        # normal = AᵀA (3×3). 오른쪽 항은 화면 x(s[2])·y(s[3]) 각각에 대해 Aᵀb 로 만든다.
        normal = [[sum(v[i]*v[j] for v in vectors) for j in range(3)] for i in range(3)]
        cx = solve(normal, [sum(v[i]*s[2] for v, s in zip(vectors, self.samples)) for i in range(3)])
        cy = solve(normal, [sum(v[i]*s[3] for v, s in zip(vectors, self.samples)) for i in range(3)])
        if not all(math.isfinite(c) for c in (*cx, *cy)):
            raise ValueError('유효하지 않은 기준점입니다.')
        self.x_coeff, self.y_coeff = cx, cy
        self.max_error = max(math.hypot(sum(c*t for c,t in zip(cx,v))-s[2],
                                        sum(c*t for c,t in zip(cy,v))-s[3]) for v,s in zip(vectors,self.samples))

    def project(self, px, py, mx, my, *, check_bounds=True):
        """project 는 내 캐릭터 게임 좌표 (px,py) 기준으로 대상 게임 좌표 (mx,my) 의 노트북 화면 픽셀을 돌려줍니다.
        보정 계수의 기울기만 쓰고 원점은 항상 화면 중앙(내 캐릭터 위치)에 고정해, 옛 설정 파일의 절편 오차가 클릭 위치를 밀지 않게 합니다.
        y_offset 은 더하지 않습니다(보정·표시·미리보기는 보정 전 좌표를 씀). check_bounds 이면 viewport 밖일 때 ValueError 입니다.
        반환값은 반올림한 정수 (x, y) 입니다.
        """
        if self.x_coeff is None or self.y_coeff is None:
            raise ValueError('좌표 보정을 먼저 완료하세요.')
        # 기준점은 캐릭터의 물리 화면 위치이며 옛 설정 파일에 맞춰진 절편과 무관하다.
        # 이 변환은 클릭 오프셋을 쓰지 않는다: 보정·표시·미리보기는 오프셋 전 좌표다.
        dx,dy = mx-px,my-py
        x = round(self.width/2 + self.x_coeff[0]*dx + self.x_coeff[1]*dy)
        y = round(self.height/2 + self.y_coeff[0]*dx + self.y_coeff[1]*dy)
        if check_bounds:
            self.check_point(x,y)
        return x,y

    def check_point(self, x, y):
        """check_point 는 (x,y) 가 화면 안이면서 게임 표시 영역(viewport) 안인지 검사하고, 밖이면 ValueError 를 냅니다.
        영역 밖 좌표를 가장자리로 잘라 보내면 의도하지 않은 곳(레터박스·다른 창)을 클릭하게 되므로 잘라내지 않고 거부합니다.
        """
        left, top, right, bottom = self.viewport
        if not (0 <= x < self.width and 0 <= y < self.height and left <= x < right and top <= y < bottom):
            raise ValueError('게임 화면 밖의 대상입니다.')

    def click_target(self, px, py, mx, my):
        """click_target 은 자동 우클릭에 보낼 최종 노트북 좌표를 돌려줍니다(project 결과에 y_offset 을 더한 값).
        추가 픽셀 오프셋은 마지막 우클릭 출력 단계에서만 더합니다. 이 단계에서만 더해야 보정 기록·미리보기와 우클릭 출력이 서로 영향을 주지 않습니다.
        오프셋을 더한 뒤 viewport 와 MONSTER_CLICK_BOUNDS 를 모두 통과해야 하며, 아니면 ValueError 입니다(Hunter 는 "화면 밖"으로 셉니다).
        """
        # 오프셋 전 좌표는 경계 검사를 건너뛴다. 오프셋을 더한 실제 출력 좌표로만 판단해야 하기 때문이다.
        x,y = self.project(px,py,mx,my,check_bounds=False)
        y = round(y + self.y_offset)
        self.check_point(x,y)
        left, top, right, bottom = MONSTER_CLICK_BOUNDS
        if not (left <= x <= right and top <= y <= bottom):
            raise ValueError('몬스터 클릭 범위 밖의 대상입니다.')
        return x,y

    def save(self, path):
        """save 는 모든 필드를 JSON 으로 path 에 씁니다.
        재실행 후에도 보정을 다시 하지 않으려고 저장합니다. 원자적 교체가 아니라 덮어쓰기라 쓰는 중 종료되면 파일이 깨질 수 있습니다.
        """
        Path(path).write_text(json.dumps(asdict(self),ensure_ascii=False,indent=2),encoding='utf-8')

    @classmethod
    def load(cls, path):
        """load 는 save 가 쓴 JSON 에서 ScreenMapping 을 만들고, samples 가 있으면 계수를 다시 맞춥니다.
        파일의 계수를 그대로 믿지 않고 samples 에서 다시 계산해 계산식이 바뀌어도 일관된 계수를 쓰게 합니다.
        모르는 키가 있으면 TypeError 가 나며, 호출자(DecisionRuntime)가 로그를 남기고 기본값을 씁니다.
        """
        obj = cls(**json.loads(Path(path).read_text(encoding='utf-8')))
        if obj.samples:
            obj.fit()
        return obj
