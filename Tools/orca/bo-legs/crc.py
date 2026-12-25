"""Compare BO SessionHealth messages at the two netsim inputs, before impairment."""
import struct
import threading


def health(packet):
    if packet[:1] == b"G":
        messages = [packet[1:]]
    elif packet[:1] == b"B":
        offset = 1
        messages = []
        while offset < len(packet):
            if offset + 2 > len(packet):
                return
            size, = struct.unpack_from("<H", packet, offset)
            offset += 2
            if not size or offset + size > len(packet):
                return
            messages.append(packet[offset:offset + size])
            offset += size
    else:
        return
    for message in messages:
        if len(message) == 12 and message[0] == 6 and message[3] == 3:
            frame, crc = struct.unpack_from("<iI", message, 4)
            if frame >= 0:
                yield frame, crc


class Checks:
    def __init__(self):
        self.lock = threading.Lock()
        self.by_direction = {"up": {}, "down": {}}
        self.conflict = False
        self.first_bad = None
        self.through = -1

    def add(self, direction, packet):
        for frame, crc in health(packet):
            with self.lock:
                a, b = self.by_direction.values()
                own = self.by_direction[direction]
                if own.setdefault(frame, crc) != crc:
                    self.conflict = True
                if frame in a and frame in b and a[frame] != b[frame]:
                    self.first_bad = frame if self.first_bad is None else min(self.first_bad, frame)
                while self.through + 1 in a and self.through + 1 in b:
                    self.through += 1

    def result(self):
        with self.lock:
            a, b = self.by_direction.values()
            frames = a.keys() & b.keys()
            return sum(a[f] == b[f] for f in frames), len(frames), self.through + 1
