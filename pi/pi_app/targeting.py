"""Shared click eligibility rules."""
from .world import is_monster

MOVEMENT_WINDOW_S = 0.5


def exclusion_reason(world, ident, entity, now):
    if ident == world.player:
        return '내 캐릭터'
    if not is_monster(entity):
        return '유저'
    if entity.x is None or entity.y is None:
        return '좌표 없음'
    busy = world.battle_exclusion_reason(ident,now)
    if busy:
        return busy
    if entity.moved_at is None or not 0 <= now-entity.moved_at <= MOVEMENT_WINDOW_S:
        return '최근 0.5초 내 실제 이동 없음'
    return None
