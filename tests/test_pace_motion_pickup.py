import types,unittest,math
from unittest.mock import patch
import pace_motion_pickup as m
class Client:
 def __init__(self,mode='ok'):self.sent=[];self.mode=mode
 def send(self,b):
  self.sent.append(b);import struct;op,size=struct.unpack_from('<HI',b);assert (op,size,len(b))==(27,m.MOVE.size,6+m.MOVE.size),'wire header must be server_smoke HEADER <HI'
  seq,x,y,_,_=m.MOVE.unpack(b[6:]);flags=2 if self.mode=='reject' else 0
  if self.mode=='stall':x,y=0.,0.
  if self.mode=='nan':x=float('nan')
  self.answer=(1031,m.ACK.pack(seq,1,x,y,flags))
 def receive(self,deadline):return self.answer
class Tests(unittest.TestCase):
 def player(self,mode='ok'):return types.SimpleNamespace(client=Client(mode),log=[])
 def test_near_no_send(self):
  p=self.player();self.assertEqual(m.approach(p,(0,0),(.5,0),1),(0,0));self.assertFalse(p.client.sent)
 def test_outside_walks_motion_and_logs(self):
  p=self.player()
  with patch.object(m.time,'sleep'):x,y=m.approach(p,(0,0),(2.2,0),1)
  self.assertLessEqual(math.hypot(x-2.2,y),1);self.assertEqual(len(p.log),len(p.client.sent));self.assertEqual(p.client.sent[0][:4],b'\x1b\x00\x0f\x00')
 def test_sequence_preserved(self):
  p=self.player();p.fixtureMoveSeq=10
  with patch.object(m.time,'sleep'):m.approach(p,(0,0),(1.1,0),1)
  self.assertEqual(p.fixtureMoveSeq,11)
 def test_refusals(self):
  for mode in ('reject','stall','nan'):
   p=self.player(mode)
   with self.subTest(mode=mode),patch.object(m.time,'sleep'),self.assertRaises(AssertionError):m.approach(p,(0,0),(2.2,0),1)
   self.assertEqual(len(p.client.sent),1)
 def test_deadline(self):
  p=self.player()
  with self.assertRaises(TimeoutError):m.approach(p,(0,0),(2,0),0)
  self.assertFalse(p.client.sent)
 def test_bad_geometry(self):
  with self.assertRaises(AssertionError):m.approach(self.player(),(0,0),(float('nan'),0),1)
 def test_sequence_exhausted(self):
  p=self.player();p.fixtureMoveSeq=2**32-1
  with patch.object(m.time,'sleep'),self.assertRaises(AssertionError):m.approach(p,(0,0),(2,0),1)
  self.assertFalse(p.client.sent)
if __name__=='__main__':unittest.main()
