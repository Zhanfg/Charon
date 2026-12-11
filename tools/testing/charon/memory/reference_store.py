# SPDX-License-Identifier: GPL-2.0-only
"""Executable SDDC lifecycle model, not a kernel data plane or benchmark."""
from dataclasses import dataclass
import hashlib
import zlib

PAGE = 4096

def digest(page):
    return hashlib.sha256(page).digest()

def inflate(payload):
    d = zlib.decompressobj()
    page = d.decompress(payload, PAGE + 1)
    if len(page) != PAGE or not d.eof or d.unused_data or d.unconsumed_tail:
        raise ValueError("invalid page frame")
    return page

def xor(a, b):
    return bytes(x ^ y for x, y in zip(a, b, strict=True))

@dataclass
class Entry:
    domain: int
    checksum: bytes
    payload: bytes
    base: int | None
    refs: int = 1

class Store:
    """Serial reference semantics; IDs never recycled, bases immutable.

    The bounded per-domain candidate scan is deliberately simple. A production
    implementation needs a similarity index, allocator limits and locking.
    """
    def __init__(self, max_candidates=8, min_gain=64, key=digest):
        if max_candidates < 0 or min_gain < 0:
            raise ValueError("invalid policy")
        self.max_candidates = max_candidates
        self.min_gain = min_gain
        self.key = key
        self.next_id = 1
        self.entries = {}
        self.slots = {}
        self.index = {}
        self.slot_keys = {}

    def _read(self, ident):
        e = self.entries[ident]
        page = inflate(e.payload)
        if e.base is not None:
            base = self.entries[e.base]
            if base.base is not None or base.domain != e.domain:
                raise ValueError("invalid base reference")
            page = xor(page, self._read(e.base))
        if digest(page) != e.checksum:
            raise ValueError("page integrity mismatch")
        return page

    def get(self, domain, slot):
        return self._read(self.slots[(domain, slot)])

    def _drop(self, ident):
        e = self.entries[ident]
        e.refs -= 1
        if e.refs < 0:
            raise AssertionError("reference underflow")
        if e.refs:
            return
        k = self.slot_keys.pop(ident)
        bucket = self.index[k]
        bucket.remove(ident)
        if not bucket:
            del self.index[k]
        del self.entries[ident]
        if e.base is not None:
            self._drop(e.base)

    def free(self, domain, slot):
        ident = self.slots.pop((domain, slot))
        self._drop(ident)

    def put(self, domain, slot, page, *, dedup=True, delta=True):
        page = bytes(page)
        if len(page) != PAGE:
            raise ValueError("expected 4 KiB")
        key = (domain, self.key(page))
        old = self.slots.get((domain, slot))
        ident = None
        if dedup:
            for candidate in self.index.get(key, ())[:self.max_candidates]:
                if self._read(candidate) == page:
                    ident = candidate
                    self.entries[ident].refs += 1
                    break
        if ident is None:
            payload = zlib.compress(page)
            base_id = None
            if delta:
                candidates = (i for i, e in reversed(self.entries.items())
                              if e.domain == domain and e.base is None)
                for _ in range(self.max_candidates):
                    candidate = next(candidates, None)
                    if candidate is None:
                        break
                    trial = zlib.compress(xor(page, self._read(candidate)))
                    if len(trial) + self.min_gain < len(payload):
                        payload, base_id = trial, candidate
            ident = self.next_id
            self.next_id += 1
            entry = Entry(domain, digest(page), payload, base_id)
            if base_id is not None:
                self.entries[base_id].refs += 1
            self.entries[ident] = entry
            self.slot_keys[ident] = key
            self.index.setdefault(key, []).append(ident)
        # Publish the replacement only after its base reference is secured.
        self.slots[(domain, slot)] = ident
        if old is not None:
            self._drop(old)
        return ident

    def stats(self):
        return {"logical_pages": len(self.slots),
                "objects": len(self.entries),
                "delta_objects": sum(e.base is not None for e in self.entries.values()),
                "encoded_payload_bytes": sum(len(e.payload) for e in self.entries.values())}
