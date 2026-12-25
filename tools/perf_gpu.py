"""Individual WebGPU timestamp queries, in their device's clock domain."""
from array import array
from heapq import heappop, heappush
from itertools import groupby


class GpuPassTimeline:
    """Retain the detailed queries only when exporting a device trace."""

    def __init__(self):
        self.starts = array('Q')
        self.durations = array('Q')
        self.submissions = array('Q')
        self.labels = []
        self.label_ids = array('I')
        self._ids = {}

    def record(self, row):
        seq, first, count, fields = row.split(' ', 3)
        seq, first, count = int(seq), int(first), int(count)
        max_u64 = (1 << 64) - 1
        entries = fields.split('|')
        if not (0 <= seq <= max_u64 and 0 <= first <= max_u64 and len(entries) == count):
            raise ValueError('invalid GPU pass header')

        # Validate the complete record before appending any of its intervals.
        passes = []
        for entry in entries:
            label, sep, values = entry.rpartition('=')
            offset, duration = map(int, values.split(','))
            if not sep or not label or min(offset, duration) < 0 or first + offset + duration > max_u64:
                raise ValueError('invalid GPU pass interval')
            passes.append((label, first + offset, duration))

        for label, start, duration in passes:
            if label not in self._ids:
                self._ids[label] = len(self.labels)
                self.labels.append(label)
            self.starts.append(start)
            self.durations.append(duration)
            self.submissions.append(seq)
            self.label_ids.append(self._ids[label])

    def events(self, cap):
        yield {'ph': 'M', 'name': 'process_name', 'pid': 1, 'tid': 0,
               'args': {'name': 'WebGPU device timestamps'}}
        order = sorted(range(len(self.starts)), key=self.starts.__getitem__)
        origin = self.starts[order[0]]
        # Crossed intervals on the same Perfetto track would be interpreted as
        # nested slices. Assign another display row only while the first is busy.
        lanes = []
        for i in order:
            start, duration, seq = self.starts[i], self.durations[i], self.submissions[i]
            if lanes and lanes[0][0] <= start:
                _, tid = heappop(lanes)
            else:
                tid = len(lanes) + 1
                yield {'ph': 'M', 'name': 'thread_name', 'pid': 1, 'tid': tid,
                       'args': {'name': f'WebGPU pass intervals {tid}'}}
            heappush(lanes, (start + duration, tid))
            args = {'submission_id': str(seq)}
            frame = cap.frame_index(seq)
            if frame is not None:
                args['tick'] = cap.frame_tick[frame]
                args['frame_kind'] = 'replay' if cap.frame_replay[frame] else 'real'
            yield {'ph': 'X', 'cat': 'WebGPU', 'name': self.labels[self.label_ids[i]], 'pid': 1, 'tid': tid,
                   'ts': (start - origin) / 1000, 'dur': duration / 1000, 'args': args}

    def gaps(self, submissions):
        """Uncovered intervals between adjacent device queries, by submission."""
        for seq, indices in groupby(range(len(self.starts)), key=self.submissions.__getitem__):
            if seq not in submissions:
                continue
            previous, covered_to, gaps = None, 0, []
            for i in sorted(indices, key=self.starts.__getitem__):
                label = self.labels[self.label_ids[i]]
                start, end = self.starts[i], self.starts[i] + self.durations[i]
                if previous is not None and start >= covered_to:
                    gaps.append((previous, label, start - covered_to))
                if previous is None or end >= covered_to:
                    previous, covered_to = label, end
            yield seq, gaps
