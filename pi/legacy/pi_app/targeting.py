"""필드 자동 우클릭 대상이 될 수 있는지 판정하는 공용 규칙입니다.

계층: 해석·판단. hunting.Hunter(실제 대상 선택)와 decision.DecisionRuntime.entity_rows(객체 목록의
"자동 클릭 판정" 열)가 같은 규칙을 쓰도록 한 곳에 모았습니다. 둘이 따로 판정하면 화면에는 "클릭 후보"라고
보이는데 실제로는 클릭하지 않는 식으로 어긋납니다.
부르는 것: world.is_monster, GameState.battle_exclusion_reason(전투/대기 신호로 인한 배제).
"""
from .world import is_monster

# MOVEMENT_WINDOW_S 는 "최근 실제로 움직인 객체"로 인정하는 시간 창(초)입니다.
# 정지한 몬스터는 이미 다른 유저와 전투 중이거나 사라졌을 가능성이 커서, 좌표가 이 시간 안에 바뀐 객체만 클릭합니다.
# 비교 기준은 entity.moved_at 과 now 모두 패킷 캡처 시각(unix 초)입니다.
MOVEMENT_WINDOW_S = 0.5


def exclusion_reason(world, ident, entity, now):
    """exclusion_reason 은 객체를 자동 우클릭 후보에서 빼야 하는 이유를 한국어 문자열로 돌려줍니다.
    후보가 될 수 있으면 None 을 돌려주므로, 호출자는 반환값을 그대로 화면·로그의 제외 사유로 씁니다.
    검사 순서: 내 캐릭터 → 유저 → 좌표 없음 → 전투/대기 신호 → 최근 0.5초 내 이동. 먼저 걸린 사유 하나만 돌려줍니다.
    now 는 unix 초(time.time())이며 entity.moved_at 과 같은 시계여야 합니다.
    """
    if ident == world.player:
        return '내 캐릭터'
    if not is_monster(entity):
        return '유저'
    if entity.x is None or entity.y is None:
        return '좌표 없음'
    busy = world.battle_exclusion_reason(ident,now)
    if busy:
        return busy
    # 최초 출현·같은 좌표 재수신은 moved_at 을 바꾸지 않으므로(world.py), 실제 좌표 변화만 "이동"으로 센다.
    # now-moved_at 이 음수(시계 역전·미래 시각)인 경우도 제외한다.
    if entity.moved_at is None or not 0 <= now-entity.moved_at <= MOVEMENT_WINDOW_S:
        return '최근 0.5초 내 실제 이동 없음'
    return None
