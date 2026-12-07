"""One-game 418x317 BGR tracker. push(frame, timestamp_seconds=None) -> None or slot 1..5.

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

import cv2
import numpy as np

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
    center, gold_mask = gold
    mask = foreground(frame)
    mask[cv2.dilate(gold_mask, np.ones((3, 3), np.uint8)) > 0] = 0
    dt = distance(mask)
    radius = float(dt.max())
    if radius < 3:
        return None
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
        return None
    target = int(np.argmin(abs(best[:, 0] - center[0])))
    pitch = np.median(np.diff(best[:, 0]))
    if abs(center[0] - best[target, 0]) > 0.5 * pitch or center[1] >= best[target, 1]:
        return None
    return best, float(np.median(dt[best[:, 1], best[:, 0]])), target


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
        # A pale trail can still occupy the entire head footprint for one frame.
        # Use the contrast of the opaque heads at calibration for slot contacts.
        core = distance((frame.min(axis=2) < self.core_limit).astype(np.uint8))
        contact = np.array(
            [core[y - m : y + m + 1, x - m : x + m + 1].max() for x, y in self.slots]
        )
        peaks = (dt >= cv2.dilate(dt, self.peak_kernel)) & (dt >= self.radius * 0.32)
        n, _, _, centers = cv2.connectedComponentsWithStats(peaks.astype(np.uint8))
        order = sorted(centers[1:n], key=lambda p: -dt[round(p[1]), round(p[0])])
        heads = []
        for p in order:
            r = dt[round(p[1]), round(p[0])]
            if all(np.linalg.norm(p - q) > max(r, s) * 1.65 for q, s in heads):
                heads.append((p, r))
        return contact / self.radius, np.array([p for p, _ in heads]).reshape(-1, 2), mask


@dataclass(eq=False)
class Vacancy:
    slot: int
    start: int  # last sampled slot contact
    end: int = -1  # first sampled return contact


def fit_leg(start, end, samples, pitch):
    """Fit a parabolic spatial arc to head observations, allowing missed silhouettes."""
    ts = np.array([s[1] for s in samples])
    u = (ts - ts[0]) / (ts[-1] - ts[0])
    # Test both constant horizontal speed and easing along the same spatial parabola.
    progress = np.array([u, (1 - np.cos(np.pi * u)) / 2])
    h = np.arange(0.35, SIZE[1] / pitch + 0.5, 0.12)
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


class MovingPair:
    """Provisional reciprocal tracks. Never assign the same head to both characters."""

    def __init__(self, a, b, slots, times, pitch):
        self.seats = (a, b)
        self.origins = slots[[a.slot, b.slot]]
        self.history = [[(times[v.start], p)] for v, p in zip(self.seats, self.origins)]
        self.positions = self.origins.astype(float)
        self.mid_seen = [False, False]
        self.pitch = pitch

    def update(self, frame, t, heads):
        choices = [None, None]
        for i in (0, 1):
            src, dst = self.seats[i], self.seats[1 - i]
            origin, goal = self.origins[i], self.origins[1 - i]
            if dst.end >= 0 and frame >= dst.end:
                self.positions[i] = goal
                self.history[i].clear()
                continue
            if frame <= src.start:
                continue
            self.positions[i] = forecast(self.history[i], origin, goal, t, self.positions[i])
            if not len(heads):
                continue
            dx = goal[0] - origin[0]
            progress = (heads[:, 0] - origin[0]) / dx
            dist = np.linalg.norm(heads - self.positions[i], axis=1)
            dist[(progress < -0.18) | (progress > 1.18)] = np.inf
            k = int(dist.argmin())
            if dist[k] < self.pitch and np.linalg.norm(heads[k] - origin) > 0.14 * self.pitch:
                choices[i] = k
        if choices[0] == choices[1]:
            return  # merged silhouette or neither visible: keep the predictions
        for i, k in enumerate(choices):
            if k is None:
                continue
            pos = heads[k]
            origin, goal = self.origins[i], self.origins[1 - i]
            u = (pos[0] - origin[0]) / (goal[0] - origin[0])
            self.mid_seen[i] |= 0.2 < u < 0.8 and abs(pos[1] - origin[1]) > 0.20 * self.pitch
            self.history[i].append((t, pos))
            self.history[i] = self.history[i][-4:]
            self.positions[i] = pos


def leg_positions(curve, samples, pitch, shared):
    """Use observations when distinguishable. Bridge overlaps from the last observed motion."""
    history, result = [], []
    for i, (frame, t, heads) in enumerate(samples):
        model = curve[i]
        nearby = heads[np.linalg.norm(heads - model, axis=1) < 0.48 * pitch]
        observed = len(nearby) > 0 and not shared[i]
        if i in (0, len(samples) - 1):
            pos, kind = model, "slot"
        elif observed:
            pos = nearby[np.argmin(np.linalg.norm(nearby - model, axis=1))]
            kind = "observed"
        else:
            pos, kind = model, "predicted"
            pos = forecast(history, curve[0], curve[-1], t, model)
        if kind != "predicted":
            history.append((t, pos))
        result.append((frame, round(float(pos[0]), 1), round(float(pos[1]), 1), kind))
    return result


def pair_fit(a, b, samples, slots, pitch):
    # A vacant slot marks departure of its occupant and arrival of its partner.
    def leg(src, dst):
        segment = [s for s in samples if src.start <= s[0] <= dst.end]
        if len(segment) < 3:
            return None
        fit = fit_leg(slots[src.slot], slots[dst.slot], segment, pitch)
        if fit is None:
            return None
        score, path = fit
        return score, path, segment

    ab, ba = leg(a, b), leg(b, a)
    if ab is None or ba is None:
        return None
    mid = (slots[a.slot, 0] + slots[b.slot, 0]) / 2
    # Check two distinguishable moving silhouettes through the middle of this pair.
    # Use distinct observations; a single blob cannot corroborate both directions.
    mid_support = []
    for _, path, observations in (ab, ba):
        support = []
        for point, (_, _, heads) in zip(path, observations):
            if abs(point[0] - mid) <= 0.32 * abs(slots[a.slot, 0] - slots[b.slot, 0]):
                support.append(
                    bool(len(heads) and np.linalg.norm(heads - point, axis=1).min() < 0.50 * pitch)
                )
        if not any(support):
            return None
        mid_support.append(np.mean(support))
    separated = False
    maps = [{s[0]: i for i, s in enumerate(z[2])} for z in (ab, ba)]
    shared = [np.zeros(len(z[1]), bool) for z in (ab, ba)]
    for f in maps[0].keys() & maps[1].keys():
        i, j = maps[0][f], maps[1][f]
        p, q = ab[1][i], ba[1][j]
        heads = ab[2][i][2]
        if not len(heads):
            continue
        dp, dq = np.linalg.norm(heads - p, axis=1), np.linalg.norm(heads - q, axis=1)
        if dp.argmin() == dq.argmin() and min(dp.min(), dq.min()) < 0.5 * pitch:
            shared[0][i] = shared[1][j] = True
        if 0 < i < len(ab[1]) - 1 and 0 < j < len(ba[1]) - 1:
            separate = (dp[:, None] < 0.50 * pitch) & (dq[None, :] < 0.50 * pitch)
            np.fill_diagonal(separate, False)
            separated |= bool(separate.any())
    # A very fast leg may already have landed when the slower one emerges from
    # their overlap. Require both the landed silhouette and its airborne partner.
    for leg, partner in ((ab, ba), (ba, ab)):
        landed = partner[1][-1]
        for point, (f, _, heads) in zip(leg[1][1:-1], leg[2][1:-1]):
            if separated or f <= partner[2][-1][0] or not len(heads):
                continue
            d0 = np.linalg.norm(heads - landed, axis=1)
            d1 = np.linalg.norm(heads - point, axis=1)
            separated = (
                d0.min() < 0.25 * pitch and d1.min() < 0.4 * pitch and d0.argmin() != d1.argmin()
            )
    if not separated or min(ab[0], ba[0]) < 0.23:
        return None
    score = (ab[0] + ba[0]) / 2 + 0.30 * min(mid_support)
    paths = [leg_positions(z[1], z[2], pitch, sh) for z, sh in zip((ab, ba), shared)]
    return float(score), paths


def compatible_pairs(group, matches):
    # Evaluate disjoint pairings jointly when four slots depart together.
    options = []

    def choose(rest, pairs, value):
        if not rest:
            options.append((value, pairs))
            return
        a, *others = rest
        choose(others, pairs, value)
        for b in others:
            key = (a, b) if (a, b) in matches else (b, a)
            if key in matches:
                choose(
                    [c for c in others if c is not b],
                    pairs + [key],
                    value + matches[key][0],
                )

    choose(group, [], 0.0)
    options.sort(key=lambda option: -option[0])
    best_score, pairs = options[0]
    for value, alternative in options[1:]:
        if best_score - value >= 0.06:
            break
        pairs = [pair for pair in pairs if pair in alternative]
    return pairs


class ShuffleTracker:
    """Call once per frame. The result is emitted exactly once; done stays terminal."""

    def __init__(self, fps=20.0, on_exchange=None):
        if not np.isfinite(fps) or fps <= 0:
            raise ValueError("fps must be positive")
        self.fps, self.on_exchange = fps, on_exchange
        self.state = "wait_medal"
        self.frame = -1
        self.now = None
        self.slots = None
        self.target = None
        self.active = {}
        self.closed = []
        self.hypotheses = {}
        self.samples = []
        self.events = []
        self.unresolved = []
        self.medal_run = 0
        self.quiet_since = None
        self.still_mask = None
        self.fallback = False

    def _compatible(self, a, b):
        if a.slot == b.slot:
            return False
        ta, tb = self.times[a.start], self.times[b.start]
        ea = self.times[a.end] if a.end >= 0 else self.now
        eb = self.times[b.end] if b.end >= 0 else self.now
        intersection = min(ea, eb) - max(ta, tb)
        return intersection > 0 and abs(ta - tb) <= max(0.12, 0.40 * min(ea - ta, eb - tb))

    def _advance_pairs(self):
        for a, b in combinations([*self.active.values(), *self.closed], 2):
            key = frozenset((a, b))
            pair = self.hypotheses.get(key)
            if pair is None:
                if not self._compatible(a, b):
                    continue
                pair = MovingPair(a, b, self.slots, self.times, self.pitch)
                self.hypotheses[key] = pair
                for sample in self.samples:
                    if sample[0] >= min(a.start, b.start):
                        pair.update(*sample)
            else:
                pair.update(*self.samples[-1])

    def _resolve(self):
        remaining = list(self.closed) + list(self.active.values())
        while remaining:
            group = [remaining.pop(0)]
            for a in group:
                for b in remaining[:]:
                    if self._compatible(a, b):
                        group.append(b)
                        remaining.remove(b)
            if any(a.end < 0 for a in group):
                continue
            matches = {}
            for a, b in combinations(group, 2):
                if self._compatible(a, b):
                    fit = pair_fit(a, b, self.samples, self.slots, self.pitch)
                    if fit is not None:
                        live = self.hypotheses[frozenset((a, b))]
                        score, paths = fit
                        matches[a, b] = (score + 0.04 * all(live.mid_seen), paths)
            pairs = compatible_pairs(group, matches)
            for a, b in pairs:
                _score, paths = matches[a, b]
                start, end = min(a.start, b.start), max(a.end, b.end)
                ev = {
                    "slots": [a.slot + 1, b.slot + 1],
                    "start_frame": start,
                    "end_frame": end,
                    "start_s": round(self.times[start], 3),
                    "first_vacant_s": round(self.times[start + 1], 3),
                    "end_s": round(self.times[end], 3),
                }
                self.events.append(ev)
                if self.on_exchange:
                    self.on_exchange(ev, paths)
            used = {v for pair in pairs for v in pair}
            for a in group:
                if a not in used and a.end - a.start >= 3:
                    self.unresolved.append(
                        {"slot": a.slot + 1, "start_frame": a.start, "end_frame": a.end}
                    )
                self.closed.remove(a)
            self.hypotheses = {k: v for k, v in self.hypotheses.items() if k.isdisjoint(group)}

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
            if self.medal_run >= max(1, round(0.12 * self.fps)):
                cal = calibrate(frame, gold)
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
        for slot, v in enumerate(strength):
            if slot in self.active:
                if v >= 0.34:
                    episode = self.active.pop(slot)
                    episode.end = self.frame
                    if episode.end - episode.start >= 2:
                        self.closed.append(episode)
            elif v < 0.28:
                self.active[slot] = Vacancy(slot, self.frame - 1)
        self._advance_pairs()
        if self.closed:
            self._resolve()
        if self.active and self.state == "wait_motion":
            self.state = "tracking"
        # Old observations never enter the next arc fit. Keep at most the still-open
        # episodes, their potential mates and one contact frame for a fresh departure.
        oldest = min((e.start for e in [*self.active.values(), *self.closed]), default=self.frame)
        while self.samples and self.samples[0][0] < oldest:
            del self.times[self.samples[0][0]]
            self.samples.pop(0)
        if self.state != "tracking":
            return None
        if (
            self.still_mask is None
            or np.count_nonzero(mask != self.still_mask) > 0.32 * self.detector.radius**2
        ):
            self.still_mask = mask
            self.quiet_since = t
        if t - self.quiet_since < 1.0 or not len(heads):
            return None
        order = list(range(1, 6))
        for e in sorted(self.events, key=lambda e: e["start_frame"]):
            a, b = (s - 1 for s in e["slots"])
            order[a], order[b] = order[b], order[a]
        self.fallback = bool(self.unresolved or self.active or self.closed or not self.events)
        self.state = "done"
        self.samples.clear()
        self.times.clear()
        self.hypotheses.clear()
        return 4 if self.fallback else order.index(self.target + 1) + 1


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
                    im = cv2.imread(str(path / rec["image"]))
                    if im is None:
                        raise ValueError(f"cannot read {rec['image']}")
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
    try:
        for timestamp, im in stream:
            answer = tracker.push(crop_game(im, crop), timestamp)
            if answer is not None:
                print(answer, flush=True)
                break
    finally:
        stream.close()
    if a.report:
        a.report.write_text(
            json.dumps(
                {
                    "start_slot": None if tracker.target is None else tracker.target + 1,
                    "answer": answer,
                    "fallback": tracker.fallback,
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
