import unittest
from same_tick_pose import HEADER,ENTITY,common_monster_ticks,samples

def snap(t,x=64,kind=2):return (1032,HEADER.pack(t,1,0,0,1)+ENTITY.pack(1,kind,x,128,0,1))
class Tests(unittest.TestCase):
 def test_same_tick_exact(self):self.assertEqual(common_monster_ticks([snap(2)],[snap(2)],1),[2])
 def test_motion_between_ticks_is_valid(self):self.assertEqual(common_monster_ticks([snap(1,10),snap(2,20)],[snap(2,20),snap(3,30)],1),[2])
 def test_wrong_same_tick_rejected(self):
  with self.assertRaises(AssertionError):common_monster_ticks([snap(2,10)],[snap(2,11)],1)
 def test_namespace(self):self.assertEqual(samples([snap(1,kind=1)],1),{})
 def test_no_common_is_not_pass(self):self.assertEqual(common_monster_ticks([snap(1)],[snap(2)],1),[])
 def test_conflicting_duplicate(self):
  with self.assertRaises(ValueError):samples([snap(2,10),snap(2,11)],1)
 def test_short(self):
  with self.assertRaises(ValueError):samples([(1032,b'')],1)
 def test_length(self):
  with self.assertRaises(ValueError):samples([(1032,snap(1)[1]+b'x')],1)
if __name__=='__main__':unittest.main()
