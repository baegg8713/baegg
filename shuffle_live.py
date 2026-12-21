"""One-game 418x317 BGR tracker. push(frame, timestamp_seconds=None) -> None or slot 1..5.

The answer is always the best estimate. tracker.fallback is True when it is a guess
(an unexplained vacancy, no exchange seen, or a near-tie between pairings).

Run: python shuffle_live.py --source 0 --fps 20
For the Pi live stream: --source - reads pre-cropped 418x317 BGR frames from stdin.
For a larger capture: --crop X Y WIDTH HEIGHT (then resized to 418x317).
An image directory is read in filename order; frames.jsonl supplies timestamps if present.
Optional --report writes detected exchanges. No labels are used for inference.
"""

import argparse
import json
import sys
import time
from dataclasses import dataclass
from itertools import combinations
from pathlib import Path


def terminal(message):
    # stdout is the Pi result socket. Diagnostics must never go there.
    print(f"[{time.strftime('%H:%M:%S')}] [shuffle_live] {message}", file=sys.stderr, flush=True)


try:
    import cv2
    import numpy as np
except ImportError as exc:
    terminal(f"라이브러리 로드 실패 · {sys.executable} · {exc}")
    raise

SIZE = (418, 317)


def medal(frame):
    hsv = cv2.cvtColor(frame, cv2.COLOR_BGR2HSV)
    mask = cv2.inRange(hsv, (8, 100, 118), (39, 255, 255))
    if not mask.any():
        return None
    # Five identical gold-brown sprites can occupy more pixels than the medal.
    # Remove their common ink colour before comparing gold components.
    ink = frame[np.min(frame, axis=2) < 190]
    if len(ink):
        body = np.median(ink, axis=0).astype(np.int16)
        similar = np.max(np.abs(frame.astype(np.int16) - body), axis=2) < 42
        mask[similar] = 0
    n, _, stats, centers = cv2.connectedComponentsWithStats(mask)
    if n < 2:
        return None
    i = 1 + np.argmax(stats[1:, cv2.CC_STAT_AREA])
    if stats[i, cv2.CC_STAT_AREA] < frame.shape[0] * frame.shape[1] * 0.0004:
        return None
    return centers[i], mask


def foreground(frame):
    # A saturated character may have one channel as bright as the background.
    return (np.min(frame, axis=2) < 205).astype(np.uint8)


def distance(mask):
    return cv2.distanceTransform(mask, cv2.DIST_L2, 5)


def calibrate(frame, gold):
    return calibration_result(frame, gold)[0]


def calibration_result(frame, gold):
    center, gold_mask = gold
    mask = foreground(frame)
    mask[cv2.dilate(gold_mask, np.ones((3, 3), np.uint8)) > 0] = 0
    dt = distance(mask)
    radius = float(dt.max())
    if radius < 3:
        return None, "금메달 검출 · 캐릭터 윤곽 미검출"
    work = dt.copy()
    points = []
    for _ in range(12):
        _, value, _, loc = cv2.minMaxLoc(work)
        if value < 0.60 * radius:
            break
        points.append(loc)
        cv2.circle(work, loc, round(2.2 * radius), 0, -1)
    best, best_score = None, 0
    for row in combinations(points, 5):
        slots = np.asarray(sorted(row), dtype=int)
        gaps = np.diff(slots[:, 0])
        if gaps.min() <= 0 or gaps.max() > 1.35 * gaps.min() or np.ptp(slots[:, 1]) > radius:
            continue
        score = dt[slots[:, 1], slots[:, 0]].sum()
        if score > best_score:
            best, best_score = slots, score
    if best is None:
        return None, "금메달 검출 · 캐릭터 5개가 한 줄로 정렬된 위치 미검출"
    target = int(np.argmin(abs(best[:, 0] - center[0])))
    pitch = np.median(np.diff(best[:, 0]))
    if abs(center[0] - best[target, 0]) > 0.5 * pitch or center[1] >= best[target, 1]:
        return None, "캐릭터 5개 검출 · 금메달 위치가 캐릭터 위와 일치하지 않음"
    return (best, float(np.median(dt[best[:, 1], best[:, 0]])), target), None


class Silhouettes:
    def __init__(self, slots, radius, reference):
        self.slots = slots
        self.radius = radius
        r = max(2, round(radius * 0.70))
        self.peak_kernel = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (2 * r + 1, 2 * r + 1))
        self.margin = max(1, round(radius * 0.12))
        centers = reference[slots[:, 1], slots[:, 0]].min(axis=1)
        self.core_limit = min(205, 255 - 0.34 * (255 - float(np.median(centers))))

    def observe(self, frame):
        mask = foreground(frame)
        dt = distance(mask)
        m = self.margin
        core = distance((frame.min(axis=2) < self.core_limit).astype(np.uint8))
        contact = np.array([core[y - m : y + m + 1, x - m : x + m + 1].max() for x, y in self.slots])
        peaks = (dt >= cv2.dilate(dt, self.peak_kernel)) & (dt >= self.radius * 0.32)
        n, _, _, centers = cv2.connectedComponentsWithStats(peaks.astype(np.uint8))
        order = sorted(centers[1:n], key=lambda p: -dt[round(p[1]), round(p[0])])
        heads = []
        for p in order:
            r = dt[round(p[1]), round(p[0])]
            if all(np.linalg.norm(p - q) > max(r, s) * 1.65 for q, s in heads):
                heads.append((p, r))
        return contact / self.radius, np.array([p for p, _ in heads]).reshape(-1, 2), mask


def fit_leg(start, end, samples, pitch):
    """Fit a parabolic spatial arc to head observations, allowing missed silhouettes."""
    ts = np.array([s[1] for s in samples])
    u = (ts - ts[0]) / (ts[-1] - ts[0])
    # Test both constant horizontal speed and easing along the same spatial parabola.
    progress = np.array([u, (1 - np.cos(np.pi * u)) / 2])
    h = np.arange(0.15, SIZE[1] / pitch + 0.5, 0.12)
    heights = np.r_[-h, h] * pitch
    g = progress[:, None, :]
    x = start[0] + (end[0] - start[0]) * g
    y = start[1] + (end[1] - start[1]) * g + heights[None, :, None] * 4 * g * (1 - g)
    xx, yy = np.broadcast_arrays(x, y)
    curves = np.stack((xx, yy), axis=-1).reshape(-1, len(ts), 2)
    scores = np.zeros(curves.shape[:2])
    for j, (_, _, heads) in enumerate(samples):
        if heads.size:
            d2 = ((curves[:, j, None, :] - heads) ** 2).sum(axis=-1).min(axis=-1)
            scores[:, j] = np.exp(-d2 / (2 * (0.30 * pitch) ** 2))
    interior = (u > 0.08) & (u < 0.92)
    if not interior.any():
        return None
    w = np.gradient(ts) * interior
    mean = np.average(scores, weights=w, axis=1)
    best = int(mean.argmax())
    return float(mean[best]), curves[best]




@dataclass(eq=False)
class Vacancy:
    slot: int
    start: int  # last sampled slot contact before the slot emptied
    left: int  # last frame its occupant sat squarely on the slot: the departure
    end: int = -1  # first sampled contact after it (-1 while still empty)


def forecast(history, origin, dest, t, fallback):
    """Continue this leg using only its earlier observations and its two fixed slots."""
    if len(history) < 2:
        return fallback
    ts = np.array([s[0] for s in history[-4:]])
    points = np.array([s[1] for s in history[-4:]])
    dx = dest[0] - origin[0]
    u = np.clip((points[:, 0] - origin[0]) / dx, 0, 1)
    speed = max(0.0, np.polyfit(ts - ts[-1], u, 1)[0])
    progress = np.clip(u[-1] + speed * (t - ts[-1]), 0, 1)
    base = origin + progress * (dest - origin)
    arc = 4 * u * (1 - u)
    offset = points[:, 1] - (origin[1] + u * (dest[1] - origin[1]))
    if arc.max() > 0.15:
        height = np.clip(arc @ offset / (arc @ arc), -SIZE[1], SIZE[1])
        base[1] += height * 4 * progress * (1 - progress)
        return base
    return fallback


def leg_positions(curve, samples, pitch):
    """Per-frame path of one leg for display: observed head when close, else the fitted arc."""
    history, result = [], []
    for i, (frame, t, heads) in enumerate(samples):
        model = curve[i]
        nearby = heads[np.linalg.norm(heads - model, axis=1) < 0.48 * pitch] if len(heads) else heads
        if i in (0, len(samples) - 1):
            pos, kind = model, "slot"
        elif len(nearby):
            pos = nearby[np.argmin(np.linalg.norm(nearby - model, axis=1))]
            kind = "observed"
        else:
            pos, kind = forecast(history, curve[0], curve[-1], t, model), "predicted"
        if kind != "predicted":
            history.append((t, pos))
        result.append((frame, round(float(pos[0]), 1), round(float(pos[1]), 1), kind))
    return result


class ShuffleTracker:
    """Call push() once per frame. The result is emitted exactly once; done stays terminal.

    Every move is a pair exchange, so each exchange empties two slots at about the same
    time and refills each with the other's character. The tracker records the empty
    periods of every slot (vacancies), and when a cluster of overlapping vacancies has
    ended it chooses the pairing that best explains them: partners leave together and
    each leg follows a vertical parabola between the two fixed slots. A vacancy that
    hides an immediate re-departure (land and leave between two frames) is split later.
    """

    ENTER, EXIT = 0.28, 0.55  # slot contact / head radius: below ENTER empties, EXIT refills
    PAIR_WINDOW = 0.6  # partners' detected departures differ by at most this (s)
    SEATED = 0.8  # contact of a character standing still on its slot
    LEAVE_S = 0.6  # longest a departure is allowed to take before the slot reads empty
    MIN_MOVE = 0.12  # no exchange is faster; one-frame dips are pale colours or occlusion
    SHORT = 0.35  # shorter vacancies may be occlusion or a pale frame: free to ignore
    MISS = 0.6  # cost of leaving a long vacancy unexplained
    SPLIT_COST = 0.25  # one more exchange than a merge explains the same vacancies with
    SURE_MARGIN = 0.2  # pairing score gap below which the answer is reported as a guess
    HISTORY_S = 30.0  # seconds of head observations kept for late re-fits
    BASE = 0.5  # a pair must beat this (fit + timing) to be worth more than nothing

    def __init__(self, fps=20.0, on_exchange=None, quiet_s=1.0):
        if not np.isfinite(fps) or fps <= 0:
            raise ValueError("fps must be positive")
        self.fps, self.on_exchange, self.quiet_s = fps, on_exchange, quiet_s
        self.state = "wait_medal"
        self.frame = -1
        self.now = None
        self.slots = None
        self.target = None
        self.active = {}  # slot -> open Vacancy
        self.seated = {}  # slot -> last frame with a character squarely on it
        self.pending = []  # closed vacancies not yet explained
        self.leftover = []  # long vacancies no pair explained (retried as splits)
        self.margins = []  # per solved cluster: best pairing score minus the runner-up
        self.pairs = []  # explained exchanges: dict with the two (vacancy, lo, hi) spans
        self.samples = []
        self.times = {}
        self.events = []
        self.unresolved = []
        self.medal_run = 0
        self.medal_frames = max(1, round(0.12 * fps))
        self.wait_reason = "금메달 미검출"
        self.quiet_since = None
        self.still_gray = None
        self.fallback = False
        self.answer = None

    # ---- time helpers -------------------------------------------------------------
    def _t(self, frame):
        return self.times[frame] if frame >= 0 else self.now

    def _span(self, v):
        return self.times[v.left], (self._t(v.end) if v.end >= 0 else self.now)

    def _length(self, v):
        """Seconds the slot was seen empty. A dropped frame does not lengthen a one-frame dip."""
        last = v.end - 1 if v.end >= 0 else self.frame
        return self._t(last) - self.times[v.start + 1] + self.frame_dt

    def _compatible(self, a, b):
        if a.slot == b.slot:
            return False
        (ta, ea), (tb, eb) = self._span(a), self._span(b)
        if min(ea, eb) <= max(ta, tb) or min(self._length(a), self._length(b)) < self.MIN_MOVE:
            return False
        return abs(ta - tb) <= self.PAIR_WINDOW

    # ---- evidence -------------------------------------------------------------------
    def _leg(self, src, dst, lo, hi):
        segment = [s for s in self.samples if lo <= s[0] <= hi]
        fit = fit_leg(self.slots[src], self.slots[dst], segment, self.pitch) if len(segment) >= 3 else None
        if fit is None:  # too fast to observe: neither for nor against
            return 0.3, None, segment
        return fit[0], fit[1], segment

    def _weight(self, a, a_lo, a_hi, b, b_lo, b_hi):
        """Score of 'slot a and slot b exchanged' over the given frame spans."""
        la = self._leg(a.slot, b.slot, a_lo, b_hi)
        lb = self._leg(b.slot, a.slot, b_lo, a_hi)
        dt = abs(self.times[a_lo] - self.times[b_lo])
        fit = 0.5 * (la[0] + lb[0]) + 0.5 * min(la[0], lb[0])
        return fit + 0.3 * np.exp(-((dt / 0.25) ** 2)) - self.BASE, (la, lb)

    def _miss(self, v):
        return self.MISS if self._length(v) >= self.SHORT else 0.0

    # ---- resolution -----------------------------------------------------------------
    def _components(self, episodes):
        comps = []
        for v in episodes:
            linked = [c for c in comps if any(self._compatible(v, w) for w in c)]
            merged = [v]
            for c in linked:
                merged += c
                comps.remove(c)
            comps.append(merged)
        return comps

    def _ready(self):
        episodes = self.pending + list(self.active.values())
        for comp in self._components(episodes):
            if any(v.end < 0 for v in comp):
                continue
            if self.now - max(self.times[v.left] for v in comp) < self.PAIR_WINDOW:
                continue
            self._solve(comp)
            for v in comp:
                self.pending.remove(v)
            self._retry_leftovers()

    def _solve(self, comp):
        comp = sorted(comp, key=lambda v: v.left)
        cand = {}
        for a, b in combinations(comp, 2):
            if self._compatible(a, b):
                cand[a, b] = self._weight(a, a.left, a.end, b, b.left, b.end)
        # A vacancy no pair can take is just left out; this keeps the search small.
        free = [v for v in comp if not any(v in k for k in cand)]
        comp = [v for v in comp if v not in free]
        best = [-np.inf, []]
        values = []

        def search(rest, chosen, value):
            if not rest:
                values.append(value)
                if value > best[0]:
                    best[:] = [value, chosen]
                return
            a, others = rest[0], rest[1:]
            search(others, chosen, value - self._miss(a))
            for b in others:
                if (a, b) in cand:
                    search([c for c in others if c is not b], chosen + [(a, b)], value + cand[a, b][0])

        search(comp, [], 0.0)
        comp += free
        values.sort(reverse=True)
        # How much the chosen pairing beat the runner-up: a small gap is a guess.
        if len(values) > 1 and any(cand):
            self.margins.append(round(float(values[0] - values[1]), 3))
        used = set()
        for a, b in best[1]:
            used |= {a, b}
            self._add_pair((a, a.left, a.end), (b, b.left, b.end), *cand[a, b])
        self.leftover += [v for v in comp if v not in used and self._miss(v) > 0]

    def _retry_leftovers(self):
        """Explain a long vacancy that no pair took, by revising an accepted exchange.

        - split: a vacancy hiding 'land, then leave at once' covers two exchanges of one
          slot. The second starts with the leftover's departure.
        - merge: a flyer grazing an empty slot cut its vacancy in two. The leftover is the
          tail of an accepted exchange's vacancy at the same slot.
        The best revision is kept when it beats leaving the vacancy unexplained."""
        open_ = [*self.active.values(), *self.pending]
        for c in sorted(self.leftover, key=lambda v: v.left):
            if any(v.left < c.left for v in open_):
                continue  # a vacancy still open may be the one hiding the re-departure
            tc = self.times[c.left]
            best = None
            for pair in self.pairs:
                for k in (0, 1):
                    e, lo, hi = pair["spans"][k]
                    f, f_lo, f_hi = pair["spans"][1 - k]
                    if self.samples[0][0] > lo:
                        continue
                    if e.slot == c.slot:
                        if not (0 <= c.start - hi <= 2 and tc - self.times[hi] <= 0.25):
                            continue
                        merged = self._weight(e, lo, c.end, f, f_lo, f_hi)
                        option = ("merge", merged[0] - pair["weight"], pair, k, merged, None)
                    else:
                        if not self.times[lo] + 0.2 < tc < self.times[hi] - 0.2:
                            continue
                        first = self._weight(e, lo, c.left, f, f_lo, f_hi)
                        if first[0] < pair["weight"] - 0.15:
                            continue  # a real hidden landing fits the shortened exchange as well
                        second = self._weight(e, c.left, hi, c, c.left, c.end)
                        gain = first[0] + second[0] - pair["weight"] - self.SPLIT_COST
                        option = ("split", gain, pair, k, first, second)
                    if option[1] > -self._miss(c) and (best is None or option[1] > best[1]):
                        best = option
            if best is None:
                continue
            kind, _, pair, k, first, second = best
            e, lo, hi = pair["spans"][k]
            self.leftover.remove(c)
            self.pairs.remove(pair)
            self.events.remove(pair["event"])
            spans = list(pair["spans"])
            spans[k] = (e, lo, c.end if kind == "merge" else c.left)
            self._add_pair(spans[0], spans[1], *(first if k == 0 else self._swap(first)))
            if kind == "split":
                self._add_pair((e, c.left, hi), (c, c.left, c.end), *second, split=True)

    @staticmethod
    def _swap(weighted):
        weight, (la, lb) = weighted
        return weight, (lb, la)

    def _add_pair(self, sa, sb, weight, legs, split=False):
        (a, a_lo, a_hi), (b, b_lo, b_hi) = sa, sb
        start, end = min(a_lo, b_lo), max(a_hi, b_hi)
        ev = {
            "slots": [a.slot + 1, b.slot + 1],
            "start_frame": start,
            "end_frame": end,
            "start_s": round(self.times[start], 3),
            "end_s": round(self.times[end], 3),
            "score": round(float(weight + self.BASE), 3),
        }
        if split:
            ev["split"] = True
        paths = [
            leg_positions(curve, seg, self.pitch) if curve is not None else []
            for _, curve, seg in legs
        ]
        self.events.append(ev)
        self.pairs.append({"spans": [sa, sb], "event": ev, "weight": weight, "paths": paths})
        if self.on_exchange:
            self.on_exchange(ev, paths)

    def order(self):
        """Character index (0..4 = starting slot) now in each slot, from confirmed exchanges."""
        order = list(range(5))
        for e in sorted(self.events, key=lambda e: (e["start_frame"], e["end_frame"])):
            a, b = (s - 1 for s in e["slots"])
            order[a], order[b] = order[b], order[a]
        return order

    # ---- frame input ----------------------------------------------------------------
    def push(self, frame, timestamp=None):
        if self.state == "done":
            return None
        if (
            not isinstance(frame, np.ndarray)
            or frame.shape != (317, 418, 3)
            or frame.dtype != np.uint8
        ):
            raise ValueError("expected a 418x317 uint8 BGR game region")
        self.frame += 1
        t = self.frame / self.fps if timestamp is None else float(timestamp)
        if not np.isfinite(t) or (self.now is not None and t <= self.now):
            raise ValueError("frame timestamps must strictly increase")
        last = self.now
        self.now = t
        if self.state == "wait_medal":
            gold = medal(frame)
            self.medal_run = self.medal_run + 1 if gold is not None else 0
            self.wait_reason = "금메달 연속 검출 대기" if gold is not None else "금메달 미검출"
            if self.medal_run >= self.medal_frames:
                cal, self.wait_reason = calibration_result(frame, gold)
                if cal is not None:
                    self.slots, radius, self.target = cal
                    self.pitch = float(np.median(np.diff(self.slots[:, 0])))
                    self.detector = Silhouettes(self.slots, radius, frame)
                    self.gold_center = gold[0]
                    self.state = "wait_medal_off"
            return None
        if self.state == "wait_medal_off":
            gold = medal(frame)
            if gold is not None and np.linalg.norm(gold[0] - self.gold_center) < 0.55 * self.pitch:
                return None
            self.state = "wait_motion"
            self.samples = [(self.frame - 1, last, self.slots)]
            self.times = {self.frame - 1: last}
        strength, heads, mask = self.detector.observe(frame)
        self.samples.append((self.frame, t, heads))
        self.times[self.frame] = t
        gaps = np.diff([s[1] for s in self.samples[-30:]])
        self.frame_dt = float(np.median(gaps)) if len(gaps) else 1 / self.fps
        for slot, v in enumerate(strength):
            if v >= self.SEATED:
                self.seated[slot] = self.frame
            if slot in self.active:
                # One frame is enough: an immediate re-departure may touch the slot only
                # once. A flyer grazing an empty slot is repaired later (merge).
                if v >= self.EXIT:
                    episode = self.active.pop(slot)
                    episode.end = self.frame
                    self.seated[slot] = self.frame  # never date a departure before this arrival
                    self.pending.append(episode)
            elif v < self.ENTER:
                # Leaving takes a while to clear the slot's centre; date it from the last
                # frame the occupant sat squarely, within a bounded look-back.
                lookback = self.frame - 1
                while (
                    lookback - 1 > self.seated.get(slot, -1)
                    and lookback - 1 in self.times
                    and t - self.times[lookback - 1] <= self.LEAVE_S
                ):
                    lookback -= 1
                left = max(self.seated.get(slot, -1), lookback, min(self.times))
                self.active[slot] = Vacancy(slot, self.frame - 1, min(left, self.frame - 1))
        self._ready()
        if self.active and self.state == "wait_motion":
            self.state = "tracking"
        # Head lists are small. Keep enough history to re-fit a split exchange later.
        while self.samples and self.samples[0][1] < t - self.HISTORY_S:
            self.samples.pop(0)
        if self.state != "tracking":
            return None
        # Quiet means no pixel changed by much: compression noise at silhouette edges stays
        # small, while moving or recoloured characters (colours cycle while shuffling) do not.
        gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
        if (
            self.still_gray is None
            or np.count_nonzero(cv2.absdiff(gray, self.still_gray) > 48) > 0.32 * self.detector.radius**2
        ):
            self.still_gray = gray
            self.quiet_since = t
        if t - self.quiet_since < self.quiet_s or self.active or self.pending:
            return None
        return self._finish()

    def _finish(self):
        self._retry_leftovers()
        self.unresolved = [
            {"slot": v.slot + 1, "start_frame": v.start, "end_frame": v.end} for v in self.leftover
        ]
        # Low confidence: an unexplained vacancy, nothing seen, or a near-tie pairing.
        self.fallback = bool(
            self.unresolved or not self.events or min(self.margins, default=1) < self.SURE_MARGIN
        )
        self.state = "done"
        self.samples.clear()
        self.answer = self.order().index(self.target) + 1
        return self.answer


def read_frames(source, fps, request_game_size=False):
    if source == "-":
        width, height = SIZE
        frame_bytes = width * height * 3
        origin = time.monotonic()
        while True:
            data = sys.stdin.buffer.read(frame_bytes)
            if not data:
                return
            if len(data) != frame_bytes:
                raise ValueError("incomplete 418x317 BGR frame on stdin")
            yield time.monotonic() - origin, np.frombuffer(data, np.uint8).reshape(height, width, 3)

    path = Path(source)
    if path.is_dir():
        log = path / "frames.jsonl"
        if log.exists():
            first = None
            with log.open(encoding="utf8") as f:
                for line in f:
                    rec = json.loads(line)
                    ts = rec["sender_ns"]
                    if first is None:
                        first = ts
                    file = path / rec["image"]
                    im = cv2.imread(str(file)) if file.exists() else None
                    if im is None:
                        continue  # a frame lost in transfer is a dropped frame, not an error
                    yield (ts - first) / 1e9, im
        else:
            names = sorted(
                p
                for p in path.iterdir()
                if p.suffix.lower() in (".jpg", ".jpeg", ".png", ".bmp", ".webp")
            )
            for i, p in enumerate(names):
                im = cv2.imread(str(p))
                if im is None:
                    raise ValueError(f"cannot read {p}")
                yield i / fps, im
        return
    device = source.isdecimal()
    cap = cv2.VideoCapture(int(source) if device else source)
    if not cap.isOpened():
        raise ValueError(f"cannot open {source}")
    if device:
        cap.set(cv2.CAP_PROP_FPS, fps)
        if request_game_size:
            cap.set(cv2.CAP_PROP_FRAME_WIDTH, SIZE[0])
            cap.set(cv2.CAP_PROP_FRAME_HEIGHT, SIZE[1])
    origin = time.monotonic()
    last = -1.0
    try:
        while True:
            ok, im = cap.read()
            if not ok:
                break
            t = time.monotonic() - origin if device else cap.get(cv2.CAP_PROP_POS_MSEC) / 1000
            if t <= last:
                t = last + 1 / fps
            yield t, im
            last = t
    finally:
        cap.release()


def crop_game(im, crop):
    if crop:
        x, y, w, h = crop
        if min(x, y) < 0 or min(w, h) <= 0 or x + w > im.shape[1] or y + h > im.shape[0]:
            raise ValueError("crop outside frame")
        im = cv2.resize(im[y : y + h, x : x + w], SIZE, interpolation=cv2.INTER_AREA)
    return im


def progress(tracker):
    if tracker.state == "wait_medal":
        return tracker.wait_reason
    if tracker.state == "wait_medal_off":
        return f"초기 위치 {tracker.target + 1}번 확인 · 메달이 사라지길 기다리는 중"
    if tracker.state == "wait_motion":
        return "메달 사라짐 · 캐릭터 움직임 미검출"
    if tracker.state == "tracking":
        return (f"추적 중 · 교환 {len(tracker.events)}회 · 빈자리 {len(tracker.active)}개"
                f" · 판정 대기 {len(tracker.pending)}개")
    reasons = []
    if not tracker.events:
        reasons.append("교환 미검출")
    if tracker.unresolved:
        reasons.append(f"미해결 이동 {len(tracker.unresolved)}개")
    if min(tracker.margins, default=1) < tracker.SURE_MARGIN:
        reasons.append("교환 후보 점수 차이 작음")
    result = "추정 결과" if tracker.fallback else "정상 판독"
    return f"{result} · {tracker.answer}번 · 교환 {len(tracker.events)}회" + (
        " · " + ", ".join(reasons) if reasons else ""
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source", default="0")
    p.add_argument("--fps", type=float, default=20.0)
    group = p.add_mutually_exclusive_group()
    group.add_argument("--crop", nargs=4, type=int, metavar=("X", "Y", "W", "H"))
    group.add_argument("--roi", nargs=2, type=int, metavar=("X", "Y"))
    p.add_argument(
        "--report", type=Path, help="optional JSON of confirmed exchanges and unresolved departures"
    )
    a = p.parse_args()
    tracker = ShuffleTracker(a.fps)
    crop = (*a.roi, *SIZE) if a.roi else a.crop
    stream = read_frames(a.source, a.fps, request_game_size=crop is None)
    answer = None
    terminal(f"실행 성공 · {Path(__file__).resolve()} · 입력 {a.source} · 첫 화면 대기")
    next_log = 0
    reported_calibration = False
    try:
        for timestamp, im in stream:
            previous = tracker.state
            answer = tracker.push(crop_game(im, crop), timestamp)
            now = time.monotonic()
            calibration_pending = tracker.state == "wait_medal" and tracker.medal_run >= tracker.medal_frames
            if previous != tracker.state or now >= next_log or (calibration_pending and not reported_calibration):
                terminal(f"{tracker.frame + 1}프레임 · {progress(tracker)}")
                reported_calibration |= calibration_pending
                next_log = now + 3
            if answer is not None:
                if a.source == "-":
                    # The Pi receiver expects exactly one ASCII digit and one LF byte.
                    sys.stdout.buffer.write(f"{answer}\n".encode("ascii"))
                    sys.stdout.buffer.flush()
                else:
                    print(answer, flush=True)
                break
    except Exception as exc:
        terminal(f"처리 오류 · {tracker.frame + 1}프레임 · {exc}")
        raise
    finally:
        stream.close()
    if answer is None:
        reason = "수신한 화면 없음" if tracker.frame < 0 else progress(tracker)
        terminal(f"결과 없이 입력 종료 · {tracker.frame + 1}프레임 · {reason}")
    if a.source == "-" and answer is None:
        p.exit(1, "Pi input ended before a shuffle result was available.\n")
    if a.report:
        a.report.write_text(
            json.dumps(
                {
                    "start_slot": None if tracker.target is None else tracker.target + 1,
                    "answer": answer,
                    "fallback": tracker.fallback,
                    "min_margin": min(tracker.margins, default=None),
                    "state": tracker.state,
                    "events": sorted(tracker.events, key=lambda e: e["start_frame"]),
                    "unresolved": tracker.unresolved,
                },
                indent=2,
            ),
            encoding="utf8",
        )


if __name__ == "__main__":
    main()
