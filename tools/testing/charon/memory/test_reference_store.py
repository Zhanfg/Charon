# SPDX-License-Identifier: GPL-2.0-only
import random
import unittest
from reference_store import Store, PAGE

class TestStore(unittest.TestCase):
    def setUp(self):
        self.rng = random.Random(118)
        self.page = self.rng.randbytes(PAGE)

    def test_alias_and_lifetime(self):
        s = Store()
        a = s.put(1,0,self.page)
        self.assertEqual(a,s.put(1,1,self.page))
        self.assertEqual(s.entries[a].refs,2)
        s.free(1,0)
        self.assertEqual(s.get(1,1),self.page)
        s.free(1,1)
        self.assertFalse(s.entries)
        self.assertFalse(s.index)

    def test_hash_collision(self):
        s = Store(key=lambda page: b"collision")
        a = s.put(1,0,self.page)
        b = s.put(1,1,self.rng.randbytes(PAGE),delta=False)
        self.assertNotEqual(a,b)
        self.assertEqual(s.get(1,0),self.page)

    def test_domain_isolation(self):
        s = Store()
        a = s.put(1,0,self.page)
        b = s.put(2,0,self.page)
        self.assertNotEqual(a,b)
        self.assertIsNone(s.entries[b].base)

    def test_delta_survives_base_slot_replacement(self):
        s = Store()
        a = s.put(1,0,self.page)
        changed = self.page[:8]+b"abcdefgh"+self.page[16:]
        b = s.put(1,1,changed)
        self.assertEqual(s.entries[b].base,a)
        s.put(1,0,self.rng.randbytes(PAGE),delta=False)
        self.assertEqual(s.get(1,1),changed)
        self.assertIn(a,s.entries)
        s.free(1,1)
        self.assertNotIn(a,s.entries)

    def test_no_reference_chains(self):
        s = Store()
        s.put(1,0,self.page)
        for n in range(1,9):
            p = bytes([n])+self.page[1:]
            i = s.put(1,n,p)
            base = s.entries[i].base
            if base is not None:
                self.assertIsNone(s.entries[base].base)
            self.assertEqual(s.get(1,n),p)

    def test_corrupt_payload_fails(self):
        s = Store()
        a = s.put(1,0,self.page)
        s.entries[a].payload = s.entries[a].payload[:-1]
        with self.assertRaises(ValueError):
            s.get(1,0)

    def test_full_lifecycle(self):
        s = Store()
        expected = {}
        for _ in range(500):
            k = (self.rng.randrange(3),self.rng.randrange(20))
            if k in expected and self.rng.randrange(4)==0:
                s.free(*k); del expected[k]
            else:
                p = bytes([self.rng.randrange(8)])+self.page[1:]
                s.put(*k,p); expected[k]=p
            for k,p in expected.items():
                self.assertEqual(s.get(*k),p)
        for k in expected:
            s.free(*k)
        self.assertFalse(s.entries)
        self.assertFalse(s.index)

if __name__ == "__main__":
    unittest.main()
