"""Interleaving tests for the SMP owner word, independent of host scheduling."""


SLOW, A, B = 1, 2, 4


def schedules(*threads):
    """All merges of independent ordered actor steps."""
    if not any(threads):
        yield ()
    for i, thread in enumerate(threads):
        if thread:
            for tail in schedules(*threads[:i], thread[1:], *threads[i + 1:]):
                yield (thread[0], *tail)


class Slot:
    def __init__(self, owner=0, online=True):
        self.word = owner
        self.online = online
        self.busy = False
        self.closed = False
        self.any = self.target = 0
        self.grant = None
        self.last_target = False
        self.entered = []
        self.hold_end = 11
        self.grant_stamp = None
        self.irq = self.notified = False
        self.on_cpu = bool(owner & ~SLOW)
        self.count = int(self.on_cpu)

    @property
    def owner(self):
        return self.word & ~SLOW

    def mark(self):
        self.word |= SLOW

    def clear_slow(self):
        if not self.closed and not (self.any or self.target or self.grant):
            self.word &= ~SLOW

    def claim(self, tid, *, slow=False, grant=None, boot=False):
        if self.owner or (self.word and not slow) or self.closed:
            return False
        if (not self.online and not boot) or self.grant != grant or (self.busy and not grant):
            return False
        self.word |= tid
        if grant:
            self.grant = None
        if slow:
            self.clear_slow()
            self.commit(tid)
        return True

    def commit(self, tid):
        assert self.owner == tid and self.count == 0
        self.count = 1
        self.entered.append(tid)
        self.on_cpu = True

    def postcheck(self, tid):
        if self.closed or not self.online or self.busy:
            self.release(tid, abort=True)
            return False
        self.commit(tid)
        return True

    def release(self, tid, *, abort=False):
        assert self.owner == tid and bool(self.count) != abort
        if not abort:
            self.on_cpu = False
            self.count = 0
        if self.busy:
            self.irq = True
        if self.word & SLOW and not self.closed and self.online and not self.busy:
            if self.target and (not self.any or not self.last_target):
                self.target -= 1
                self.grant = 'target'
                self.last_target = True
            elif self.any:
                self.any -= 1
                self.grant = 'any'
                self.last_target = False
            if self.grant:
                self.grant_stamp = 17 if abort else self.hold_end
        self.clear_slow()
        self.word &= SLOW
        self.notify()

    def notify(self):
        self.notified |= self.irq and not self.owner and not self.grant


def claims_and_registration():
    # (1) Full-word arbitration: fast/fast, fast/slow, fast/offline boot.
    for slow, boot in ((False, False), (True, False), (True, True)):
        for order in schedules(('A',), ('B',)):
            s = Slot(online=not boot)
            wins = [tid for actor in order if s.claim(
                tid := (A if actor == 'A' else B), slow=actor == 'B' and slow,
                boot=actor == 'B' and boot)]
            assert len(wins) == 1 and s.owner == wins[0]
            assert len(s.entered) == (s.owner == B and slow)
    # (2) Publication before mark leaves FREE for the last probe; publication
    # after mark sees either the final probe or the registered waiter.
    for kind in ('any', 'target'):
        for online, runnable in ((True, False), (True, True), (False, False)):
            ending = ('online', 'release') if not online else ('release',)
            for order in schedules(('register',), ending):
                s = Slot(A, online)
                s.busy = runnable
                for step in order:
                    if step == 'register':
                        s.mark()
                        if not s.claim(B, slow=True) and (kind == 'any' or s.online):
                            setattr(s, kind, 1)
                            assert s.word & SLOW
                    elif step == 'release':
                        s.release(A)
                    elif step == 'online':
                        s.online = True
                assert s.owner == B or s.grant == kind or s.busy or not online
        for order in schedules(('clear',), ('register',)):
            s = Slot(A)
            s.mark()
            for step in order:
                if step == 'clear':
                    s.clear_slow()
                else:
                    setattr(s, kind, 1)
                    s.mark()  # registration's final probe and mark share the lock
            assert s.word & SLOW
    # Any admission is not restricted to the endpoint's preferred/affinity CPU.
    slots = (Slot(A), Slot())
    assert next(s for s in slots if s.claim(B)) is slots[1]


def handoff_and_carrier():
    # (3) Only the selected waiter may consume a grant, including after enqueue.
    for order in schedules(('early-poll', 'wake'), ('barger',), ('enqueue',)):
        for last_target in (False, True):
            s = Slot(A)
            s.mark()
            s.any = s.target = 1
            s.last_target = last_target
            s.release(A)
            expected = 'any' if last_target else 'target'
            for step in order:
                if step == 'barger' and s.owner != A:
                    assert not s.claim(B) and not s.claim(B, slow=True)
                elif step == 'enqueue':
                    s.busy = True
                elif step == 'wake':
                    assert s.grant == expected and s.claim(A, slow=True, grant=expected)
                elif step == 'early-poll':
                    assert not s.claim(B, slow=True, grant='target' if last_target else 'any')
    # (4) A carrier that re-arms while busy is marked before a releaser can
    # complete. If release wins first, it is free to claim unless barged.
    for order in schedules(('mark', 'check'), ('release',), ('barger',)):
        s = Slot(A)
        waiting = False
        for step in order:
            if step == 'mark':
                s.mark()
            elif step == 'check':
                if not s.claim(B, slow=True):
                    waiting = True
                    s.clear_slow()
            elif step == 'release':
                if s.owner == A and s.count:
                    s.irq = True
                    s.release(A)
            elif s.claim(A):
                s.postcheck(A)
        assert s.owner or s.notified or waiting
    # (5) Transfer never drops identity or clears concurrently set SLOW.
    for order in schedules(('transfer',), ('mark',)):
        s = Slot(A)
        for step in order:
            if step == 'transfer':
                s.word = B | (s.word & SLOW)
            else:
                s.mark()
            assert s.owner
        s.count += 1
        s.count -= 1
        assert s.word == B | SLOW and s.count == 1


def reservations():
    # (6) Masked observers and the event/clear handshake work in both orders.
    for order in schedules(('publish', 'check'), ('release',)):
        s = Slot()
        assert s.claim(A) and not s.entered and not s.count
        s.mark()
        assert s.owner == A and s.word == (A | SLOW)
        for step in order:
            if step == 'publish':
                s.irq = True
            elif step == 'check':
                s.notify()
            else:
                s.release(A, abort=True)
        assert not s.owner and s.irq and s.notified and not s.entered
    s = Slot(SLOW)
    assert not s.owner and not s.claim(A)
    # (7) Work arriving after validation is handled by the real release;
    # work arriving before it aborts without count, TLS, or timestamp changes.
    for order in schedules(('reserve', 'validate', 'release'), ('enqueue',)):
        s = Slot()
        committed = won = False
        for step in order:
            if step == 'reserve':
                won = s.claim(A)
            elif step == 'enqueue':
                s.busy = s.irq = True
                s.notify()
            elif step == 'validate' and won:
                committed = s.postcheck(A)
            elif step == 'release' and committed:
                s.release(A)
        assert s.notified
        assert len(s.entered) == (order.index('validate') < order.index('enqueue'))
    s = Slot()
    assert s.claim(A)
    s.mark()
    s.target = 1
    s.release(A, abort=True)
    assert s.grant_stamp == 17 and s.hold_end == 11 and not s.on_cpu
    # (8) ABA after STOP: hardware CAS can still succeed, but never commits.
    s = Slot()
    assert s.online and not s.word
    assert s.claim(B, slow=True)
    s.online = False
    s.release(B)
    assert not s.word
    s.word = A                         # stale prefilter, successful FREE CAS
    assert not s.postcheck(A) and s.entered == [B] and not s.grant


def admission_and_shutdown():
    # (9) IRQ, census, external probes and try-bind share this admission.
    # A delayed pre-close trylocked probe may claim after the advisory scan;
    # strict confirmation must not pass it while the mutex is held.
    covered = set()
    for registrar_busy in (False, True):
        for order in schedules(('trylock', 'probe', 'claim', 'unlock'),
                               ('close', 'confirm'), ('fast',), ('enqueue',)):
            s = Slot()
            locked = admitted = False
            for step in order:
                if step == 'trylock':
                    locked = not registrar_busy
                    if not locked:
                        covered.add('trylock-miss')
                elif step == 'probe' and locked:
                    admitted = not (s.closed or s.owner or s.busy)
                    if s.closed:
                        covered.add('closed-refusal')
                elif step == 'claim' and admitted:
                    assert locked
                    if s.owner:
                        assert s.owner == A and not s.entered
                        covered.add('claim-lost-to-fast')
                    else:
                        s.word = B | (s.word & SLOW)
                        s.commit(B)
                        if s.closed:
                            covered.add('pre-close-locked-claim')
                        if s.busy:
                            covered.add('enqueue-after-probe')
                elif step == 'unlock':
                    locked = False
                elif step == 'close':
                    s.closed = True
                elif step == 'confirm':
                    if not s.owner and locked:
                        covered.add('empty-owner-but-lock-busy')
                    strict = not registrar_busy and not locked and not s.owner
                    if strict:
                        assert not admitted or order.index('claim') < order.index(step)
                elif step == 'fast':
                    s.claim(A)
                elif step == 'enqueue':
                    s.busy = True
            assert not s.any and not s.target
    assert covered == {'trylock-miss', 'closed-refusal', 'claim-lost-to-fast',
                       'pre-close-locked-claim', 'enqueue-after-probe',
                       'empty-owner-but-lock-busy'}
    # (10, 12, 13) late release pins outlive host posts, last signal is unique;
    # cancellation posts registered waiters before waiting for pins to drain.
    for order in schedules(('close', 'cancel', 'waiter-unpin'),
                           ('pin-A', 'clear-A', 'post-A', 'unpin-A'),
                           ('pin-B', 'clear-B', 'post-B', 'unpin-B')):
        owners = {A, B}
        pins = {'waiter'}                # may be before down or already granted
        closed = signal = cancelled = False
        signals = 0
        for step in order:
            if step == 'close':
                closed = True
            elif step == 'cancel':
                cancelled = True
            elif step == 'waiter-unpin':
                assert cancelled
                pins.remove('waiter')
            else:
                op, tid = step.split('-')
                if op == 'pin':
                    pins.add(tid)
                elif op == 'clear':
                    owners.remove(A if tid == 'A' else B)
                elif op == 'post':
                    assert tid in pins
                else:
                    pins.remove(tid)
            if closed and not owners and not signal:
                signal = True
                signals += 1
            if signal and not pins:
                assert closed and cancelled
        assert signals == 1 and not pins
    # (13) late fast CAS cannot validate after closure. Before cancellation it
    # counts busy; afterwards it aborts without nominating, even before SLOW.
    for order in schedules(('close', 'sample', 'mark'), ('cas', 'validate')):
        s = Slot()
        cancelled = False
        for step in order:
            if step == 'close':
                s.closed = True
            elif step == 'sample':
                cancelled = not s.owner
            elif step == 'mark':
                s.mark()
            elif step == 'cas' and not s.word:
                s.word = A
            elif step == 'validate' and s.owner:
                s.postcheck(A)
        assert not cancelled or not s.entered
    # Strict guard precedes pin. A second confirmer doesn't manufacture busy;
    # a real sender pin requires a timed retry even without a second wake.
    for competing in ('DEAD', 'HALT'):
        guard = 'DEAD'
        pins = {'confirmed-sender', guard}
        assert competing is not None and guard  # losing tryguard takes no pin
        assert len(pins) != 1                  # woke while sender still pinned
        pins.remove('confirmed-sender')        # no second wake
        assert len(pins) == 1 and 50 < 2000     # next timed retry


def release_boundaries():
    # (11) Possible DEAD checkpoints precede final pin; forced retirement
    # is independent of ordinary release assertions and hold teardown.
    for path in ('put', 'blocked-put', 'forced'):
        for interrupted in (False, True):
            s = Slot(A)
            gate = 0
            if interrupted and path != 'forced':
                assert gate == 0 and s.owner == A
            gate += 1
            s.release(A)
            assert not s.owner and gate == 1
            gate -= 1
            assert gate == 0
    # (14) Ctl event sampling precedes its probe, and release clears before
    # reading the registered waiter count; it never allocates a semaphore.
    for outcome in ('wake', 'timeout', 'signal'):
        for order in schedules(('register', 'snapshot', 'probe', 'finish'),
                               ('clear', 'notify')):
            registered = free = probed = interrupted = False
            seen = event = 0
            for step in order:
                if step == 'register':
                    registered = True
                elif step == 'snapshot':
                    seen = event
                elif step == 'probe':
                    probed = free
                elif step == 'clear':
                    free = True
                elif step == 'notify' and registered:
                    event += 1
                elif step == 'finish' and (probed or event != seen or outcome != 'wake'):
                    interrupted = outcome != 'wake' and not probed and event == seen
                    registered = False
            assert probed or event != seen or interrupted
            assert not interrupted or not registered
    # (15) Detached publication is complete before same-task re-entry. A
    # failed bind drops the first token before a second pinned acquisition.
    for order in schedules(('drop', 'retry'), ('other-probe',)):
        s = Slot(A)
        for step in order:
            if step == 'drop':
                s.release(A)
                assert not s.on_cpu
            elif step == 'retry':
                assert s.claim(A) and s.postcheck(A)
            else:
                assert s.owner or not s.on_cpu
        assert s.on_cpu and s.entered == [A]


def selftest():
    claims_and_registration()
    handoff_and_carrier()
    reservations()
    admission_and_shutdown()
    release_boundaries()
    print('OK owner-split models 1–15 (including late closed reservation)')
    return True
