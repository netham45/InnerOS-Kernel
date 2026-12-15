"""Minimal protobuf writer for Perfetto traces (stdlib only).

A `.pftrace` file is a `Trace` message: a stream of `repeated TracePacket packet = 1`, each framed as
`0x0A <varint length> <TracePacket bytes>`.  This module encodes just the messages pfview emits.

Field numbers, checked against perfetto's fused proto
https://raw.githubusercontent.com/google/perfetto/main/protos/perfetto/trace/perfetto_trace.proto
(the merge of protos/perfetto/trace/{trace,trace_packet,track_event/*,interned_data/*}.proto):

  Trace            packet = 1
  TracePacket      timestamp = 8, track_event = 11, interned_data = 12, trusted_packet_sequence_id = 10,
                   sequence_flags = 13 (SEQ_INCREMENTAL_STATE_CLEARED = 1, SEQ_NEEDS_INCREMENTAL_STATE = 2),
                   track_descriptor = 60
  TrackDescriptor  uuid = 1, name = 2, process = 3, thread = 4, parent_uuid = 5, counter = 8,
                   child_ordering = 11 (UNKNOWN 0, LEXICOGRAPHIC 1, CHRONOLOGICAL 2, EXPLICIT 3),
                   sibling_order_rank = 12 (int32), description = 14
  ProcessDescriptor  pid = 1, process_name = 6
  ThreadDescriptor   pid = 1, tid = 2, thread_name = 5
  CounterDescriptor  unit = 3, unit_name = 6
  TrackEvent       debug_annotations = 4, type = 9 (SLICE_BEGIN 1, SLICE_END 2, INSTANT 3, COUNTER 4),
                   name_iid = 10, track_uuid = 11, counter_value = 30 (int64), name = 23,
                   double_counter_value = 44, flow_ids = 47 (fixed64), terminating_flow_ids = 48 (fixed64)
  DebugAnnotation  name_iid = 1, uint_value = 3, int_value = 4, double_value = 5, string_value = 6, name = 10
  InternedData     event_names = 2, debug_annotation_names = 3
  EventName / DebugAnnotationName   iid = 1, name = 2

Every value is encoded the proto2 way (no packing; none of the fields above is packed).
"""

import struct

# TracePacket
PACKET_TIMESTAMP = 8
PACKET_TRACK_EVENT = 11
PACKET_INTERNED_DATA = 12
PACKET_SEQ_ID = 10
PACKET_SEQ_FLAGS = 13
PACKET_TRACK_DESCRIPTOR = 60
SEQ_INCREMENTAL_STATE_CLEARED = 1
SEQ_NEEDS_INCREMENTAL_STATE = 2
# TrackDescriptor
TD_UUID, TD_NAME, TD_PROCESS, TD_THREAD, TD_PARENT_UUID, TD_COUNTER = 1, 2, 3, 4, 5, 8
TD_CHILD_ORDERING, TD_SIBLING_ORDER_RANK, TD_DESCRIPTION = 11, 12, 14
ORDER_LEXICOGRAPHIC, ORDER_CHRONOLOGICAL, ORDER_EXPLICIT = 1, 2, 3
# ProcessDescriptor / ThreadDescriptor / CounterDescriptor
PROC_PID, PROC_NAME = 1, 6
THREAD_PID, THREAD_TID, THREAD_NAME = 1, 2, 5
COUNTER_UNIT, COUNTER_UNIT_NAME = 3, 6
# TrackEvent
TE_DEBUG_ANNOTATIONS, TE_TYPE, TE_NAME_IID, TE_TRACK_UUID, TE_NAME = 4, 9, 10, 11, 23
TE_COUNTER_VALUE, TE_DOUBLE_COUNTER_VALUE, TE_FLOW_IDS, TE_TERMINATING_FLOW_IDS = 30, 44, 47, 48
SLICE_BEGIN, SLICE_END, INSTANT, COUNTER = 1, 2, 3, 4
# DebugAnnotation
DA_NAME_IID, DA_UINT, DA_INT, DA_DOUBLE, DA_STRING, DA_NAME = 1, 3, 4, 5, 6, 10
# InternedData
INTERN_EVENT_NAMES, INTERN_DEBUG_ANNOTATION_NAMES = 2, 3

_MASK64 = (1 << 64) - 1
_SMALL = [bytes((i,)) for i in range(128)]


def varint(n):
    """Encode an unsigned (or negative, as two's complement 64-bit) integer."""
    if n < 128 and n >= 0:
        return _SMALL[n]
    if n < 0:
        n &= _MASK64
    out = bytearray()
    while n > 0x7F:
        out.append((n & 0x7F) | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)


def tag(field, wire):
    return varint((field << 3) | wire)


def f_varint(field, n):
    return tag(field, 0) + varint(n)


def f_bytes(field, data):
    return tag(field, 2) + varint(len(data)) + data


def f_str(field, text):
    return f_bytes(field, text.encode('utf-8', 'replace'))


def f_fixed64(field, n):
    return tag(field, 1) + struct.pack('<Q', n & _MASK64)


def f_double(field, x):
    return tag(field, 1) + struct.pack('<d', x)


# --------------------------------------------------------------------- messages

def debug_annotation(name=None, name_iid=None, uint=None, int_=None, double=None, string=None):
    out = bytearray()
    if name_iid is not None:
        out += f_varint(DA_NAME_IID, name_iid)
    if name is not None:
        out += f_str(DA_NAME, name)
    if uint is not None:
        out += f_varint(DA_UINT, uint)
    if int_ is not None:
        out += f_varint(DA_INT, int_)
    if double is not None:
        out += f_double(DA_DOUBLE, double)
    if string is not None:
        out += f_str(DA_STRING, string)
    return bytes(out)


def track_event(type_, track_uuid, name_iid=None, name=None, counter_value=None,
                double_counter_value=None, flow_ids=(), terminating_flow_ids=(), annotations=()):
    """`annotations`: iterable of encoded DebugAnnotation messages."""
    out = bytearray()
    for a in annotations:
        out += f_bytes(TE_DEBUG_ANNOTATIONS, a)
    out += f_varint(TE_TYPE, type_)
    if name_iid is not None:
        out += f_varint(TE_NAME_IID, name_iid)
    out += f_varint(TE_TRACK_UUID, track_uuid)
    if name is not None:
        out += f_str(TE_NAME, name)
    if counter_value is not None:
        out += f_varint(TE_COUNTER_VALUE, counter_value)
    if double_counter_value is not None:
        out += f_double(TE_DOUBLE_COUNTER_VALUE, double_counter_value)
    for fid in flow_ids:
        out += f_fixed64(TE_FLOW_IDS, fid)
    for fid in terminating_flow_ids:
        out += f_fixed64(TE_TERMINATING_FLOW_IDS, fid)
    return bytes(out)


def process_descriptor(pid, process_name=None):
    out = f_varint(PROC_PID, pid)
    if process_name is not None:
        out += f_str(PROC_NAME, process_name)
    return out


def thread_descriptor(pid, tid, thread_name=None):
    out = f_varint(THREAD_PID, pid) + f_varint(THREAD_TID, tid)
    if thread_name is not None:
        out += f_str(THREAD_NAME, thread_name)
    return out


def counter_descriptor(unit_name=None):
    return f_str(COUNTER_UNIT_NAME, unit_name) if unit_name else b''


def track_descriptor(uuid, parent_uuid=None, name=None, process=None, thread=None, counter=None,
                     child_ordering=None, sibling_order_rank=None, description=None):
    """`process`/`thread`/`counter`: encoded sub-messages (see the *_descriptor helpers)."""
    out = bytearray(f_varint(TD_UUID, uuid))
    if name is not None:
        out += f_str(TD_NAME, name)
    if process is not None:
        out += f_bytes(TD_PROCESS, process)
    if thread is not None:
        out += f_bytes(TD_THREAD, thread)
    if parent_uuid is not None:
        out += f_varint(TD_PARENT_UUID, parent_uuid)
    if counter is not None:
        out += f_bytes(TD_COUNTER, counter)
    if child_ordering is not None:
        out += f_varint(TD_CHILD_ORDERING, child_ordering)
    if sibling_order_rank is not None:
        out += f_varint(TD_SIBLING_ORDER_RANK, sibling_order_rank)
    if description:
        out += f_str(TD_DESCRIPTION, description)
    return bytes(out)


def interned_data(event_names=None, debug_annotation_names=None):
    """{iid: name} dicts -> InternedData message."""
    out = bytearray()
    for iid, name in (event_names or {}).items():
        out += f_bytes(INTERN_EVENT_NAMES, f_varint(1, iid) + f_str(2, name))
    for iid, name in (debug_annotation_names or {}).items():
        out += f_bytes(INTERN_DEBUG_ANNOTATION_NAMES, f_varint(1, iid) + f_str(2, name))
    return bytes(out)


def packet(timestamp=None, track_event_=None, track_descriptor_=None, interned=None,
           seq_id=1, flags=SEQ_NEEDS_INCREMENTAL_STATE):
    """One framed TracePacket (ready to append to a Trace stream)."""
    out = bytearray()
    if timestamp is not None:
        out += f_varint(PACKET_TIMESTAMP, timestamp)
    if track_event_ is not None:
        out += f_bytes(PACKET_TRACK_EVENT, track_event_)
    if track_descriptor_ is not None:
        out += f_bytes(PACKET_TRACK_DESCRIPTOR, track_descriptor_)
    out += f_varint(PACKET_SEQ_ID, seq_id)
    if interned is not None:
        out += f_bytes(PACKET_INTERNED_DATA, interned)
    if flags:
        out += f_varint(PACKET_SEQ_FLAGS, flags)
    return frame(bytes(out))


def frame(packet_bytes):
    """Trace.packet framing: field 1, length-delimited."""
    return b'\x0a' + varint(len(packet_bytes)) + packet_bytes


class TraceWriter:
    """Append-only .pftrace file."""

    def __init__(self, path):
        self.path = path
        self.f = open(path, 'wb')
        self.bytes = 0
        self.packets = 0

    def write(self, data, packets=1):
        self.f.write(data)
        self.bytes += len(data)
        self.packets += packets

    def close(self):
        self.f.close()
