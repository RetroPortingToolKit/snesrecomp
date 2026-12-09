"""Read-only image provenance around emission; never a guest execution guard.

An image proxy observes bytes before decode pruning. Length comparisons retain
the predicate, including negative answers, rather than pretending an absent
byte was read. Native analysis and emission use the same range/bounds schema.
"""

from __future__ import annotations

from collections.abc import Mapping
from contextvars import ContextVar
from functools import wraps
import hashlib
import re


_collector = ContextVar("snes_source_collector", default=None)
_recording = ContextVar("snes_image_reads", default=None)


def body_digest(source):
    start = re.search(r"^(?:RecompReturn|void) \w+\(CpuState \*cpu\) \{", source, re.M)
    if start is None:
        raise ValueError("native body has no function definition")
    end = re.search(r"^}\s*$", source[start.end():], re.M)
    if end is None:
        raise ValueError("native body has no closing brace")
    return hashlib.sha256(source[start.start():start.end() + end.end()].rstrip().encode()).hexdigest()


def merged_ranges(ranges):
    result = []
    for offset, length in sorted(set(map(tuple, ranges))):
        if length <= 0:
            continue
        end = offset + length
        if result and offset <= result[-1][0] + result[-1][1]:
            result[-1][1] = max(end, result[-1][0] + result[-1][1]) - result[-1][0]
        else:
            result.append([offset, length])
    return result


class _Length(int):
    __hash__ = int.__hash__
    def __new__(cls, value, domain):
        obj = super().__new__(cls, value)
        obj.domain = domain
        return obj

    def _bound(self, end):
        active = _recording.get()
        if active is not None:
            active.bounds.add((self.domain, max(0, int(end)), int(self) >= end))

    def __lt__(self, other):
        self._bound(int(other))
        return int(self) < other

    def __le__(self, other):
        self._bound(int(other) + 1)
        return int(self) <= other

    def __gt__(self, other):
        self._bound(int(other) + 1)
        return int(self) > other

    def __ge__(self, other):
        self._bound(int(other))
        return int(self) >= other

    def __eq__(self, other):
        self._bound(int(other))
        self._bound(int(other) + 1)
        return int(self) == other

    def __ne__(self, other):
        return not self == other

    def _arithmetic(self, other, operation, reverse=False):
        active = _recording.get()
        if active is not None:
            active.exact_sizes.add((self.domain, int(self)))
        return operation(int(other), int(self)) if reverse else operation(int(self), int(other))

    def __add__(self, other): return self._arithmetic(other, int.__add__)
    def __radd__(self, other): return self._arithmetic(other, int.__add__, True)
    def __sub__(self, other): return self._arithmetic(other, int.__sub__)
    def __rsub__(self, other): return self._arithmetic(other, int.__sub__, True)
    def __mod__(self, other): return self._arithmetic(other, int.__mod__)
    def __rmod__(self, other): return self._arithmetic(other, int.__mod__, True)
    def __mul__(self, other): return self._arithmetic(other, int.__mul__)
    def __rmul__(self, other): return self._arithmetic(other, int.__mul__, True)
    def __floordiv__(self, other): return self._arithmetic(other, int.__floordiv__)
    def __rfloordiv__(self, other): return self._arithmetic(other, int.__floordiv__, True)


def image_length(image):
    # A plain byte slice was already recorded as a complete requested range
    # by its parent proxy. Its local length is not the whole image's length.
    return recorded_length(len(image), "buffer") if isinstance(image, ImageReads) else len(image)


def recorded_length(value, domain="image"):
    return _Length(value, domain) if _recording.get() is not None else value


class ImageReads:
    """A bytes-compatible, immutable view. Cache identity is per recording."""

    __hash__ = object.__hash__

    def __init__(self, image, owner):
        self.image = image
        self.owner = owner

    def __len__(self):
        return len(self.image)

    def _whole(self):
        self.owner.ranges.append((0, len(self.image)))
        self.owner.exact_sizes.add(("buffer", len(self.image)))

    def __getitem__(self, key):
        size = len(self.image)
        if isinstance(key, slice):
            if key.step not in (None, 1) or key.stop is None or (key.start or 0) < 0 or key.stop < 0:
                self.owner.exact_sizes.add(("buffer", size))
            if key.step not in (None, 1):
                first, stop, step = key.indices(size)
                count = len(range(first, stop, step))
                if count:
                    last = first + (count - 1) * step
                    self.owner.ranges.append((min(first, last), abs(last - first) + 1))
                return self.image[key]
            start = 0 if key.start is None else key.start
            stop = size if key.stop is None else key.stop
            if start < 0: start = max(0, size + start)
            if stop < 0: stop = max(0, size + stop)
            self.owner.ranges.append((start, max(0, stop - start)))
        else:
            if key < 0:
                self.owner.exact_sizes.add(("buffer", size))
            offset = key if key >= 0 else size + key
            if offset >= 0:
                self.owner.ranges.append((offset, 1))
        return self.image[key]

    def __bytes__(self):
        self._whole()
        return self.image

    def __buffer__(self, flags):
        self._whole()
        return memoryview(self.image)

    def __iter__(self):
        self._whole()
        return iter(self.image)

    def __getattr__(self, name):
        # Methods implemented by the bytes C API cannot expose individual
        # reads. Their complete input is therefore recorded conservatively.
        member = getattr(self.image, name)
        self._whole()
        return member


class FactReads(Mapping):
    def __init__(self, values, owner):
        self.values, self.owner = values, owner

    def __iter__(self): return iter(self.values)
    def __len__(self): return len(self.values)

    def __getitem__(self, key):
        if isinstance(key, tuple) and len(key) == 3:
            pc, m, x = key
            self.owner.proof_dependencies.add(f"{pc & 0xFFFFFF:06X}:M{m & 1}X{x & 1}")
        return self.values[key]


class FunctionReads:
    def __init__(self, key):
        self.key = key
        self.ranges = []
        self.bounds = set()
        self.exact_sizes = set()
        self.instructions = []
        self.proof_dependencies = set()
        self.decode_depth = 0
        self.primary_graph_seen = False

    def json(self, source):
        match = re.search(r"^RecompReturn (\w+)\(CpuState \*cpu\) \{", source, re.M)
        if match is None:
            raise ValueError(f"no emitted body for source recording {self.key}")
        symbol = match[1]
        return {
            "symbol": symbol,
            "body_sha256": body_digest(source),
            "ranges": merged_ranges(self.ranges),
            "bounds": sorted(self.bounds),
            "exact_sizes": sorted(self.exact_sizes),
            "instruction_ranges": merged_ranges(self.instructions),
            "proof_dependencies": sorted(self.proof_dependencies),
            "direct_calls": sorted(set(re.findall(r"\b(\w+_M[01]X[01])\s*\(cpu\)", source)) - {symbol}),
        }


class Collector:
    def __init__(self, previous=None):
        self.nodes = dict(previous or {})

    def __enter__(self):
        self.token = _collector.set(self)
        return self

    def __exit__(self, *exc):
        _collector.reset(self.token)


def record_generated_function(function):
    @wraps(function)
    def run(rom, bank, start, entry_m, entry_x, **kwargs):
        collector = _collector.get()
        if collector is None:
            return function(rom, bank, start, entry_m, entry_x, **kwargs)
        key = f"{((bank & 255) << 16) | (start & 65535):06X}:M{entry_m & 1}X{entry_x & 1}"
        reads = FunctionReads(key)
        for name in ("callee_exit_mx", "callee_exit_mx_modes"):
            if kwargs.get(name) is not None:
                kwargs[name] = FactReads(kwargs[name], reads)
        token = _recording.set(reads)
        try:
            source = function(ImageReads(rom, reads), bank, start, entry_m, entry_x, **kwargs)
        finally:
            _recording.reset(token)
        collector.nodes[key] = reads.json(source)
        return source
    return run


def record_decoded_graph(function):
    @wraps(function)
    def run(rom, bank, start, entry_m, entry_x, **kwargs):
        reads = _recording.get()
        if reads is None:
            return function(rom, bank, start, entry_m, entry_x, **kwargs)
        reads.decode_depth += 1
        try:
            graph = function(rom, bank, start, entry_m, entry_x, **kwargs)
            key = f"{((bank & 255) << 16) | (start & 65535):06X}:M{entry_m & 1}X{entry_x & 1}"
            if reads.decode_depth == 1 and key == reads.key and not reads.primary_graph_seen:
                reads.primary_graph_seen = True
                from snes65816 import rom_offset
                for decoded in graph.insns.values():
                    insn = decoded.insn
                    reads.instructions.append((rom_offset((insn.addr >> 16) & 255, insn.addr & 65535), insn.length))
            return graph
        finally:
            reads.decode_depth -= 1
    return run
