"""Mechanical latch search over a per-lane series of Stage-3 busy times.

A "latch" is a permanent switch into a slow state that persists to the end of
the run, as opposed to a spike. Used by run_timing_harness.py to classify
slow-state runs.
"""

MINIMUM_LATCH_PERSISTENCE_RECORD_COUNT = 2
"""A latch must PERSIST -- state held from the trigger point through the end
of the run. A trailing tail of exactly one over-threshold record cannot
demonstrate persistence (there is no second record to confirm the state was
held); it is indistinguishable from an ordinary trailing spike. Two or more
trailing over-threshold records is the minimum evidence of a hold. This
constant does not affect true latches, which by definition persist over many
trailing records, not just one."""


def find_latch_index(busy_values_ms, threshold_ms):
    """Return the first index i such that busy_values_ms[i:] are ALL above
    threshold_ms and that tail holds at least
    MINIMUM_LATCH_PERSISTENCE_RECORD_COUNT records. Returns None if the series
    never latches (including an empty or too-short series).
    """
    for i in range(len(busy_values_ms)):
        tail = busy_values_ms[i:]
        if len(tail) < MINIMUM_LATCH_PERSISTENCE_RECORD_COUNT:
            break
        if all(v > threshold_ms for v in tail):
            return i
    return None
