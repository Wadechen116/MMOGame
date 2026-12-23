"""Fixture-only walking for Motion v1; retains every received packet for the oracle."""
import math,struct,time
MOVE=struct.Struct('<IffBH');ACK=struct.Struct('<IIffB')
def approach(player, position, drop, timeout):
    x,y=map(float,position);tx,ty=map(float,drop)
    if not all(map(math.isfinite,(x,y,tx,ty))):raise AssertionError('nonfinite pickup geometry')
    end=time.monotonic()+timeout
    while math.hypot(tx-x,ty-y)>1:
        if time.monotonic()>=end:raise TimeoutError('pickup motion deadline')
        time.sleep(.1)
        if time.monotonic()>=end:raise TimeoutError('pickup motion deadline')
        distance=math.hypot(tx-x,ty-y);step=min(.2,distance-.8)
        nx,ny=x+(tx-x)*step/distance,y+(ty-y)*step/distance
        direction=(3 if tx>x else 2) if abs(tx-x)>abs(ty-y) else (1 if ty>y else 0)
        seq=getattr(player,'fixtureMoveSeq',0)+1
        if seq>=2**32:raise AssertionError('move sequence exhausted')
        player.fixtureMoveSeq=seq;player.client.send(struct.pack('<HI',27,MOVE.size)+MOVE.pack(seq,nx,ny,direction,0))
        while True:
            opcode,body=player.client.receive(end);player.log.append((opcode,body))
            if opcode!=1031:continue
            if len(body)!=ACK.size:raise AssertionError('malformed SelfAck')
            acknowledged,_,ax,ay,flags=ACK.unpack(body)
            if acknowledged<seq:continue
            if acknowledged!=seq or flags&~3 or flags&2:raise AssertionError('move not accepted')
            if not math.isfinite(ax) or not math.isfinite(ay):raise AssertionError('invalid corrected position')
            if not .001<math.hypot(ax-x,ay-y)<=.201 or math.hypot(tx-ax,ty-ay)>=distance:
                raise AssertionError('move correction made invalid progress')
            x,y=ax,ay;break
    return x,y
