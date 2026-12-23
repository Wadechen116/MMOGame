"""Compare one authoritative monster at common simulation ticks, never entry-time Spawn poses.
S2C_WorldSnapshot (1032) + MotionEntity layout: Shared/Protocol.h. R-30 (helper by Codex, r30-independent-20261223)."""
import struct
HEADER=struct.Struct('<IHBHH')
ENTITY=struct.Struct('<IBiiBB')
def samples(packets, monster_id):
    result={}
    for opcode, body in packets:
        if opcode!=1032:continue
        if len(body)<HEADER.size:raise ValueError('short snapshot')
        tick,count,flags,part,parts=HEADER.unpack_from(body)
        if count>200 or flags & ~1 or not 1<=parts<=64 or part>=parts or len(body)!=HEADER.size+count*ENTITY.size:
            raise ValueError('invalid snapshot shape')
        seen=set()
        for i in range(count):
            ident,kind,x,y,direction,state=ENTITY.unpack_from(body,HEADER.size+i*ENTITY.size)
            if not ident or kind not in (1,2) or direction>3 or state>3 or (kind,ident) in seen:raise ValueError('invalid entity')
            seen.add((kind,ident))
            if (kind,ident)!=(2,monster_id):continue
            value=(x,y,direction,state)
            if tick in result and result[tick]!=value:raise ValueError('conflicting same-tick entity')
            result[tick]=value
    return result

def common_monster_ticks(left,right,monster_id):
    a,b=samples(left,monster_id),samples(right,monster_id)
    common=sorted(a.keys() & b.keys())
    if any(a[t]!=b[t] for t in common):raise AssertionError('same-tick monster pose differs across entries')
    return common


def carried_monster_ticks(left, right, monster_id):
    """R-30: WorldSnapshot is a per-observer delta (only changed entities; keyframes staggered by observer id), so an
    idle monster appears at different ticks on two entries and the plain intersection can stay empty forever. Each
    entry's pose at tick t is its latest sample at or before t (the delta carries every change). Compares at every
    sample tick of either entry from the tick both have a sample on; returns the compared ticks (empty = not proven)."""
    a, b = samples(left, monster_id), samples(right, monster_id)
    if not a or not b:
        return []
    start = max(min(a), min(b))
    ticks = sorted(t for t in a.keys() | b.keys() if t >= start)

    def at(series, tick):
        return series[max(t for t in series if t <= tick)]
    if any(at(a, t) != at(b, t) for t in ticks):
        raise AssertionError('carried monster pose differs across entries')
    return ticks
