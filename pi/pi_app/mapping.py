"""Calibrated player-relative affine map into host physical screen pixels."""
from dataclasses import dataclass, field, asdict
import json
import math
from pathlib import Path

MONSTER_CLICK_BOUNDS = (250, 75, 1600, 890)


def solve(matrix, values):
    rows = [list(map(float, row)) + [float(value)] for row, value in zip(matrix, values)]
    for col in range(3):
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
    width: int = 1920
    height: int = 1080
    y_offset: float = -80.0
    # Clickable host game viewport: left, top, right, bottom (exclusive).
    viewport: list = field(default_factory=lambda: [240, 0, 1680, 1080])
    x_coeff: tuple | None = None
    y_coeff: tuple | None = None
    samples: list = field(default_factory=list)
    max_error: float | None = None
    method: str = 'anchors'
    offset_unit: str = 'screen_pixels'

    def fit(self):
        self.x_coeff = self.y_coeff = None
        if len(self.samples) < 3:
            raise ValueError('기준점이 3개 이상 필요합니다.')
        vectors = [[s[0], s[1], 1] for s in self.samples]
        normal = [[sum(v[i]*v[j] for v in vectors) for j in range(3)] for i in range(3)]
        cx = solve(normal, [sum(v[i]*s[2] for v, s in zip(vectors, self.samples)) for i in range(3)])
        cy = solve(normal, [sum(v[i]*s[3] for v, s in zip(vectors, self.samples)) for i in range(3)])
        if not all(math.isfinite(c) for c in (*cx, *cy)):
            raise ValueError('유효하지 않은 기준점입니다.')
        self.x_coeff, self.y_coeff = cx, cy
        self.max_error = max(math.hypot(sum(c*t for c,t in zip(cx,v))-s[2],
                                        sum(c*t for c,t in zip(cy,v))-s[3]) for v,s in zip(vectors,self.samples))

    def project(self, px, py, mx, my, *, check_bounds=True):
        if self.x_coeff is None or self.y_coeff is None:
            raise ValueError('좌표 보정을 먼저 완료하세요.')
        # Anchor is the character's physical screen position, irrespective of
        # fitted intercepts in older configuration files. This transform never
        # uses the click offset: calibration, display and preview are unshifted.
        dx,dy = mx-px,my-py
        x = round(self.width/2 + self.x_coeff[0]*dx + self.x_coeff[1]*dy)
        y = round(self.height/2 + self.y_coeff[0]*dx + self.y_coeff[1]*dy)
        if check_bounds:
            self.check_point(x,y)
        return x,y

    def check_point(self, x, y):
        left, top, right, bottom = self.viewport
        if not (0 <= x < self.width and 0 <= y < self.height and left <= x < right and top <= y < bottom):
            raise ValueError('게임 화면 밖의 대상입니다.')

    def click_target(self, px, py, mx, my):
        """Extra pixel offset only at the final right-click output stage."""
        x,y = self.project(px,py,mx,my,check_bounds=False)
        y = round(y + self.y_offset)
        self.check_point(x,y)
        left, top, right, bottom = MONSTER_CLICK_BOUNDS
        if not (left <= x <= right and top <= y <= bottom):
            raise ValueError('몬스터 클릭 범위 밖의 대상입니다.')
        return x,y

    def save(self, path):
        Path(path).write_text(json.dumps(asdict(self),ensure_ascii=False,indent=2),encoding='utf-8')

    @classmethod
    def load(cls, path):
        obj = cls(**json.loads(Path(path).read_text(encoding='utf-8')))
        if obj.samples:
            obj.fit()
        return obj
