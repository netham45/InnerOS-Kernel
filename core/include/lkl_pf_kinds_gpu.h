/* Packed pairs are high32:low32 unless noted; IDs are local to core. */
PF_KIND(GPU_JOB_ENQUEUE, 0x400, "a=job; b=queue:avail16:head16; c=inbox depth (0 for bypass)")
PF_KIND(GPU_JOB_TAKE, 0x401, "a=job; b=queue:avail16:head16; c=inbox depth after take (high32) and oldest sampled age ns (low32)")
PF_KIND(GPU_JOB_HEADER, 0x402, "a=job; b=ctx:opcode; c=guest fence ID")
PF_KIND(GPU_JOB_BYTES, 0x403, "a=job; b=readable:writable bytes; c=flags:ring index")
PF_KIND(GPU_JOB_DISPATCH, 0x404, "a=job; b=leader job for coalesced submits (0 otherwise); c=0")
PF_KIND(GPU_JOB_RESULT, 0x405, "a=job; b=response opcode (0 for cursor); c=renderer sync value (0 if none)")
PF_KIND(GPU_JOB_USED, 0x406, "a=job; b=queue:avail16:head16; c=used bytes:used index16 and IRQ requested bit16")
PF_KIND(GPU_JOB_ANSWER, 0x407, "a=job; b=scanout local frame ID or 0; c=used bytes")
PF_KIND(GPU_JOB_WAIT, 0x408, "a=job; b=reason; c=blocker context/job/resource or seq, according to reason")
PF_KIND(GPU_JOB_WAIT_BEGIN, 0x409, "a=job; b=reason; c=blocker context/job/resource or seq, according to reason")
/* Wait reasons: 1 fixed blob (ctx), 2 fixed sync wait (ctx), 3 parked resource lifetime (ctx),
 * 4 lifetime vs renderer use (ctx), 5 flush vs writer status (ctx), 6 context FIFO (ctx),
 * 7 peer import (ctx), 8 own fixed status (ctx), 9 shared peer status (ctx),
 * 10 retirement barrier (job), 11 anchor transaction (resource), 12 replay inbox (0),
 * 13 ring GPU fence (sync value), 14 ring response order (sync value),
 * 15 legacy response order (job), 16 create sync reply (ctx), 17 submit status reply (ctx),
 * 18 blob reply (resource), 19 import/attach reply (resource), 20 retirement proof (resource),
 * 21 scanout wait-to-launch (resource), 22 scanout in-flight result (frame ID),
 * 23 retirement blocked by readback (resource), 24 retirement blocked by RAM exports (resource),
 * 25 pending context import reply (ctx), 26 pending context sync creation (ctx). */
PF_KIND(GPU_JOB_CANCEL, 0x40a, "a=job; b=0; c=0")
PF_KIND(GPU_JOB_BYPASS, 0x40b, "a=job; b=reason (1 disabled cursor, 2 no job slot, 3 stopping); c=request chain bytes")
PF_KIND(GPU_RETIRE_HELD, 0x40c, "a=job (no answer); b=proof kind:failure reason (1 stream lost, 2 refused, 3 deadline, 4 context lost, 5 dumb alias orphaned, 6 blob owner lost, 7 scanout alias orphaned); c=resource or 0")
PF_KIND(GPU_JOB_NOTIFY, 0x40d, "a=job; b=queue:avail16:head16; c=Linux IRQ (emitted only if used publish raises one)")
PF_KIND(GPU_JOB_RESOURCE, 0x40e, "a=job; b=explicit resource ID; c=opcode")
PF_KIND(GPU_WORKER, 0x410, "a=class (1 job, 2 event, 3 readback pickup, 4 tick, 5 idle, 6 retire, 7 deadline, 8 release, 9 cursor in wait); b=job, event cookie, or readback frame according to class; c=0")
PF_KIND(GPU_EVENT_OBSERVE, 0x411, "a=kqueue cookie; b=event flags; c=event depth")
PF_KIND(GPU_EVENT_TAKE, 0x412, "a=kqueue cookie; b=event flags; c=event depth after take")
PF_KIND(GPU_VQ_PROCESS, 0x413, "a=queue; b=avail:consumed indices at end; c=0")
PF_KIND(GPU_VQ_LOCK, 0x414, "a=queue; b=job (0 for queue kick); c=1 process lock, 2 used lock")
PF_KIND(GPU_IRQ_RAISE, 0x415, "a=Linux IRQ; b=bits; c=previous latch")
PF_KIND(GPU_IRQ_ACK, 0x416, "a=Linux IRQ; b=latched bits; c=acked bit mask")
PF_KIND(GPU_IRQ_DISPATCH, 0x417, "a=Linux IRQ; b=0; c=0")
PF_KIND(GPU_VTEST_SEND, 0x420, "a=connection serial:per-connection request ordinal; b=guest ctx:vtest opcode; c=FreeBSD errno:bytes sent")
PF_KIND(GPU_VTEST_RECV, 0x421, "a=connection serial:per-connection request ordinal; b=guest ctx:vtest opcode; c=FreeBSD errno:bytes received")
PF_KIND(GPU_VTEST_SUBMIT, 0x422, "a=connection serial:per-connection request ordinal; b=sync ID:virtio ring; c=sync value")
PF_KIND(GPU_BELL_WAIT, 0x423, "a=oldest job; b=ctx:sync ID; c=sync value")
PF_KIND(GPU_BELL_FD, 0x424, "a=oldest job; b=ctx:sync ID; c=sync value")
PF_KIND(GPU_BELL_ARM, 0x425, "a=kqueue cookie; b=ctx:sync ID; c=sync value")
PF_KIND(GPU_VENUS_CMD, 0x426, "a=job; b=Venus wire command:flags; c=Venus wire ring handle (0 if absent)")
PF_KIND(GPU_CONTEXT, 0x427, "a=core ctx; b=capset; c=connection serial")
PF_KIND(GPU_JOB_VTEST, 0x428, "a=job; b=connection serial:per-connection request ordinal; c=0")
PF_KIND(GPU_VENUS_SEQ, 0x429, "a=job; b=Venus wire command (190 NotifyRing, 251 SubmitVirtqueueSeqno, 252 WaitVirtqueueSeqno, 253 WaitRingSeqno); c=seqno (full wire width)")
PF_KIND(GPU_BELL_REWAIT_BEGIN, 0x42a, "a=oldest job; b=ctx:sync ID; c=sync value; next SYNC_WAIT blocked by connection owner")
PF_KIND(GPU_BELL_REWAIT, 0x42b, "a=oldest job; b=ctx:sync ID; c=sync value; next SYNC_WAIT blocked by connection owner")
PF_KIND(GPU_FRAME_ARRIVE, 0x430, "a=job; b=resource; c=0")
PF_KIND(GPU_FRAME_LAUNCH, 0x431, "a=local frame ID; b=resource:route (1 copy2D, 2 blob, 3 readback, 4 zero-copy 3D, 5 zero-copy dumb); c=wire img_seq or 0")
PF_KIND(GPU_FRAME_MEMBER, 0x432, "a=local frame ID; b=flush job; c=guest fence ID")
PF_KIND(GPU_FRAME_STAGE, 0x433, "a=local frame ID; b=stage (1 readback begin, 2 readback end, 3 pickup, 4 copy done, 5 present begin, 6 present return, 7 callback, 8 drop, 9 timeout, 10 readback fail, 11 copy begin); c=stage value (bytes, errno or wire sequence)")
PF_KIND(GPU_FRAME_GATE, 0x434, "a=head flush job; b=reason bit (1 readback, 2 frame in flight, 4 writer, 8 buffer, 16 image); c=resource")
PF_KIND(GPU_FRAME_WL, 0x435, "a=local frame ID; b=Wayland surface object ID; c=Wayland frame callback object ID")
PF_KIND(GPU_FRAME_IMAGE, 0x436, "a=local frame ID; b=presenter image handle; c=wire img_seq")
PF_KIND(GPU_FRAME_WRITER, 0x437, "a=flush job; b=writer core ctx; c=writer ring 0 sync value")
PF_KIND(GPU_FRAME_GATE_BEGIN, 0x438, "a=head flush job; b=reason bit (same as GPU_FRAME_GATE); c=resource")
PF_KIND(GPU_FRAME_ROUTE, 0x439, "a=local frame ID; b=resource:new route (same enum as GPU_FRAME_LAUNCH); c=0")
PF_KIND(GPU_FLUSH_FENCE_ANSWER, 0x43a, "a=guest flush fence ID; b=core flush job; c=flags:response type (emitted at actual virtqueue answer)")
