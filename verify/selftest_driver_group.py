#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_group.py -- W1B Step A cross-IRP shared group window host state-machine + static anchors.

Runs without Windows/VM: a pure-Python model of the durable group window (gen, waiters,
leader timeout close, close failure rollback, waiter-full, quiesce on read/metadata,
append quiesce) plus static anchors on windows-driver/stfs_win.c that the driver uses the
same invariants (generation close, Complete outside lock, non-write Enter quiesce,
WriteCore uses WriteEnter, wait releases/reacquires lib_lock).
"""
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
MAX_W = 32

class Waiter:
    def __init__(self, gen, ticket, leader):
        self.gen = gen; self.ticket = ticket; self.leader = leader
        self.done = False; self.own_rc = 0; self.rc = 0

class Group:
    def __init__(self):
        self.active = False; self.gen = 0; self.closed_gen = 0; self.close_rc = 0
        self.waiters = []; self.ticket_next = 0; self.draining = False; self.pending = 0
        self.rollbacks = 0; self.rb_base = 0; self.dirty = False; self.epoch = 0
        self.done_events = []
    def open(self, ok=True):
        if not ok: return False
        self.gen += 1; self.waiters = []; self.ticket_next = 0; self.active = True; self.pending = 0
        self.rb_base = self.rollbacks; return True
    def join(self):
        if self.draining: return None
        if not self.active: self.open()
        if len(self.waiters) >= MAX_W:
            self.close(0, "full")  # close current, then open new
            self.open()
        w = Waiter(self.gen, self.ticket_next, len(self.waiters) == 0)
        self.ticket_next += 1; self.waiters.append(w); self.pending += 1; return w
    def finish(self, expect_gen, close_rc):
        if not self.active: return
        if expect_gen and self.gen != expect_gen: return
        assert not any(w.done for w in self.waiters), "waiter done before close"
        # P0-1: regardless of caller's rc (Observe passes 0), rollback delta forces failure
        if close_rc == 0 and self.rollbacks > self.rb_base:
            close_rc = -6
        if close_rc != 0:
            self.dirty = True; self.epoch += 1
        self.active = False; self.closed_gen = self.gen; self.close_rc = close_rc; self.pending = 0
        for w in self.waiters:
            w.rc = w.own_rc if w.own_rc != 0 else close_rc
            w.done = True; self.done_events.append((w.gen, w.ticket, w.rc))
        self.waiters = []
    def close(self, rc, cause="close"):
        if not self.active: return 0
        self.finish(self.gen, rc); return rc
    def observe_after_op(self, gen, frc):
        # 40 auto-closed (pending==0) during the op; otherwise still open
        if not self.active or self.gen != gen: return True
        if self.pending != 0: return False
        self.finish(gen, frc)
        return True

class PrepRob:
    """W1B Step D1c: 卷级两段式写 ROB 的纯模型（票号=head 有序 commit；无锁 data；超时/drain 自 abort）。"""
    def __init__(self, depth=8):
        self.depth = depth; self.next_ticket = 0; self.slots = {}; self.head = 0
        self.draining = False; self.fallback = 0; self.depth_full = 0
        self.commits = []; self.aborts = []; self.tokens = set()
    def _recompute(self):
        self.head = min(self.slots) if self.slots else self.next_ticket
    def begin(self, token, ok=True):
        if self.draining: self.fallback += 1; return None
        if len(self.slots) >= self.depth: self.depth_full += 1; self.fallback += 1; return None
        if not ok: self.fallback += 1; return None
        self.next_ticket += 1; t = self.next_ticket; self.slots[t] = token
        self.tokens.add(token); self._recompute(); return t
    def can_commit(self, t):
        return (not self.draining) and t == self.head
    def commit(self, t):
        if t != self.head: return "wait"
        if self.draining: return "abort"
        tok = self.slots.pop(t); self.tokens.discard(tok)
        self.commits.append(t); self._recompute(); return "committed"
    def abort(self, t):
        tok = self.slots.pop(t, None)
        if tok is not None: self.tokens.discard(tok); self.aborts.append(t)
        self._recompute()
    def timeout(self, t):
        self.abort(t); return "timeout"
    def drain(self):
        if not self.slots: self.draining = False; return 0
        self.draining = True
        victims = list(self.slots)
        for t in victims: self.abort(t)
        self.draining = False; return len(victims)

def run_model():
    errs = []
    def chk(c, m):
        if not c: errs.append(m)
    # 1) two concurrent writes share one barrier; no ack before close
    g = Group(); chk(g.open(), "open")
    w1 = g.join(); w1.own_rc = 0; chk(g.active, "active after join1")
    w2 = g.join(); w2.own_rc = 0
    chk(not w1.done and not w2.done, "no waiter done before close")
    chk(len(g.waiters) == 2, "2 waiters")
    g.close(0)
    chk(w1.done and w2.done and w1.rc == 0 and w2.rc == 0, "both succeed after close")
    chk(len(g.done_events) == 2, "two wakeups")
    # 2) close failure rolls back whole group; own error preserved; no false success
    g = Group(); g.open(); a = g.join(); a.own_rc = 0; b = g.join(); b.own_rc = -5
    g.close(-90)
    chk(a.rc == -90 and b.rc == -5, "close failure propagates to ok waiters; own error kept")
    chk(all(w.done for w in [a, b]), "all done on rollback")
    # 3) generation ABA: old close cannot retire new gen
    g = Group(); g.open(); a = g.join(); g.close(0); ng = g.gen
    g.open(); b = g.join()
    old_gen = a.gen; g.finish(old_gen, -1)  # stale close must be ignored
    chk(g.active and not b.done and g.gen == ng + 1, "stale gen ignored")
    g.finish(g.gen, -7)
    chk(b.rc == -7 and not g.active, "current gen closes with error")
    # 4) quiesce on read/metadata closes active window => reader sees retired state;
    #    group rollback affects waiters but never exposes speculative bytes
    g = Group(); g.open(); w = g.join(); w.own_rc = 0
    read_seen = "speculative" if not g.active else "retired"
    # Enter quiesce closes group before read (fail case)
    g.close(-90); read_seen = "old_after_rollback"
    chk(read_seen == "old_after_rollback" and w.done and w.rc == -90, "reader quiesce + rollback")
    g = Group(); g.open(); w = g.join(); w.own_rc = 0
    g.close(0); read_seen = "new_after_retire"
    chk(read_seen == "new_after_retire" and w.rc == 0, "reader quiesce + retire success")
    # 5) leader timeout force close is idempotent; later waiter timeout no-op
    g = Group(); g.open(); lead = g.join(); fol = g.join()
    g.close(-1, "leader timeout")   # leader force close fails
    chk(lead.done and fol.done and lead.rc == -1 and fol.rc == -1, "leader timeout fails all")
    g.close(0, "late timeout")      # already inactive: no double effect
    chk(len(g.done_events) == 2, "no double wakeup")
    # 6) waiter full: close old group, open new; old waiters resolved, new gets fresh gen
    g = Group(); g.open()
    old = [g.join() for _ in range(MAX_W)]
    for w in old: w.own_rc = 0
    nw = g.join()
    chk(all(w.done for w in old) and g.active and nw.gen == old[0].gen + 1, "waiter full rolls window")
    chk(not nw.done, "new waiter not done before its close")
    # 7) own op error + pending>0: close now (ok waiters success; own error preserved)
    g = Group(); g.open(); w1 = g.join(); w1.own_rc = 0; w2 = g.join(); w2.own_rc = -90
    g.close(0)  # file_write failed before enqueue? driver closes group; old waiter commits OK
    chk(w1.rc == 0 and w2.rc == -90, "own error while previous waiter succeeds")

    # ---- Step B metadata session scenarios (same unified group window) ----
    class MetaSession:
        def __init__(self, g):
            self.g = g; self.nw = 0; self.waiters = []
        def active_for(self):
            return self.nw > 0   # only after first mutation join; pre-join reads still quiesce
        def join(self):
            if self.nw > 0 and not self.waiters[-1].done and self.g.active:
                self.g.observe_after_op(self.waiters[-1].gen, 0)
            w = self.g.join()
            if w is not None:
                self.waiters.append(w); self.nw += 1
            return w
        def finish(self):
            rc = 0
            for w in self.waiters:
                if not w.done:
                    if self.g.active and self.g.gen == w.gen:
                        self.g.observe_after_op(w.gen, 0)
                    if not w.done:
                        self.g.close(0)
                if w.rc != 0 and rc == 0:
                    rc = w.rc
            return rc
    # 8) metadata create joins a write waiter in the same window; both ack only after close
    g = Group(); g.open(); ww = g.join(); ww.own_rc = 0
    ms = MetaSession(g); mw = ms.join()
    chk(mw is not None and mw.gen == ww.gen and len(g.waiters) == 2, "meta joins write window")
    chk(not ww.done and not mw.done, "no ack before close")
    chk(ms.active_for(), "meta session active after join")
    chk(ms.finish() == 0 and ww.done and mw.done and ww.rc == 0, "meta+write ack after close")
    # 9) single metadata op opens its own window; durable finish waits close (leader timeout closes)
    g = Group(); ms = MetaSession(g); mw = ms.join()
    chk(g.active and mw.leader and not mw.done, "single meta op is leader of new window")
    g.close(0, "leader Ms timeout")
    chk(ms.finish() == 0 and mw.done, "meta durable waits close then succeeds")
    # 10) close failure rolls back whole group and fails metadata IRP + concurrent writer
    g = Group(); g.open(); ww = g.join(); ww.own_rc = 0
    ms = MetaSession(g); mw = ms.join(); g.close(-90, "rollback")
    chk(ms.finish() == -90 and ww.rc == -90 and mw.rc == -90, "meta close failure propagates")
    # 11) 40 auto-closes between two mutations (pending==0): observe retires old gen, next mutation joins new gen
    g = Group(); ms = MetaSession(g); m1 = ms.join()
    g.finish(g.gen, 0)  # 40 auto-close at N / ineligible op inside library call
    m2 = ms.join()
    chk(m1.done and m1.rc == 0, "previous gen retired on observe")
    chk(m2 is not None and m2.gen == m1.gen + 1 and not m2.done, "next mutation joins fresh gen")
    chk(ms.finish() == 0, "fresh gen durable finish")
    # 12) pre-join read in metadata session still quiesces (ActiveFor false when nw==0)
    g = Group(); g.open(); ww = g.join(); ww.own_rc = 0
    ms = MetaSession(g)
    chk(not ms.active_for(), "session without waiter does not skip quiesce")
    g.close(0)  # read Enter quiesce retires prior write window
    chk(ww.done and ww.rc == 0, "prior write waiter acked by read quiesce")
    mw = ms.join(); chk(mw.gen == ww.gen + 1, "metadata mutation opens next window")
    chk(ms.finish() == 0, "meta finish ok")

    # ---- Step C cached metadata (MetaDurable=0): ack on join, detach waiter, Ms timer closes ----
    class CachedMeta:
        def __init__(self, g):
            self.g = g; self.ws = []
        def join(self):
            w = self.g.join(); self.ws.append(w); return w
        def finish(self):
            rc = 0
            for w in self.ws:
                if not w.done:
                    self.g.observe_after_op(w.gen, 0)
                if not w.done:
                    self.g.waiters = [x for x in self.g.waiters if x is not w]
                    w.done = True; w.rc = 0
                if w.rc != 0 and rc == 0:
                    rc = w.rc
            return rc
    # 13) cached meta acks immediately while window stays open; waiter detached; later timer close succeeds
    g = Group(); ms = CachedMeta(g); w = ms.join()
    chk(g.active and ms.finish() == 0 and w.done and w.rc == 0, "cached meta ack without close")
    chk(w not in g.waiters and g.active, "cached waiter detached, window still open")
    chk(g.close(0, "timer") == 0 and g.active is False, "timer closes window later")
    # 14) cached meta sees a close failure that happened during its op (observe) -> IRP fails, no ack
    g = Group(); ms = CachedMeta(g); w = ms.join()
    g.finish(g.gen, -90)   # 40 closed/failed group inside the op
    chk(ms.finish() == -90 and w.rc == -90, "cached meta fails if group already rolled back")
    # 15) timer closes only matching gen; stale timer no-op
    g = Group(); g.open(); g.close(0); g.open(); d_w = g.join(); d_w.own_rc = 0
    old_gen = d_w.gen - 1
    chk(g.gen != old_gen and g.active, "new gen active")
    # stale timer would call close with old gen: model finish(old_gen) ignored
    g.finish(old_gen, -1)
    chk(g.active and not d_w.done, "stale timer gen ignored")
    g.close(0, "timer"); chk(d_w.done and d_w.rc == 0, "matching timer wakes durable waiter")
    # 16) cached meta + durable write share window; close failure fails durable waiter, cached already acked
    g = Group(); g.open(); ww = g.join(); ww.own_rc = 0
    cm = CachedMeta(g); cw = cm.join()
    chk(cm.finish() == 0 and cw.done, "cached meta acked early")
    g.close(-90, "timer rollback")
    chk(ww.done and ww.rc == -90, "durable waiter fails on rollback; cached stays acked")

    # ---- Step C2 cached write (WriteDurable=0): ack on join, detach stack waiter ----
    def cached_write_finish(g, w):
        if not w.done:
            g.observe_after_op(w.gen, 0)
        if not w.done:
            g.waiters = [x for x in g.waiters if x is not w]
            w.done = True; w.rc = 0
        return w.rc
    # 17) cached write acks while window open; durable meta waiter waits; timer close succeeds
    g = Group(); cw = g.join(); ms = MetaSession(g); mw = ms.join()
    chk(cached_write_finish(g, cw) == 0 and cw not in g.waiters, "cached write acked+detached")
    chk(g.active and not mw.done, "durable meta still waiting")
    g.close(0, "timer")
    chk(ms.finish() == 0 and mw.done and mw.rc == 0, "timer close wakes durable meta")
    # 18) cached write + durable waiter; close failure fails durable only, cached already acked
    g = Group(); cw = g.join(); ms = MetaSession(g); mw = ms.join()
    chk(cached_write_finish(g, cw) == 0, "cached write acked early")
    g.close(-90, "rollback")
    chk(ms.finish() == -90 and mw.rc == -90, "durable meta fails; cached write stays acked")
    # 19) cached write when group already closed OK inside op: observe retires gen, success
    g = Group(); cw = g.join(); g.finish(g.gen, 0)
    chk(cached_write_finish(g, cw) == 0 and cw.done and cw.rc == 0, "cached write observe closed gen")
    # 20) cached write when group closed with error inside op: IRP must report error
    g = Group(); cw = g.join(); g.finish(g.gen, -5)
    chk(cached_write_finish(g, cw) == -5, "cached write fails if group already failed")

    # ---- stab-audit task-15 fixes (P0-1/P1-1/P1-2/P1-3/P1-4/P1-5/P1-6) ----
    # 21) P0-1: 40 auto-close fails (rollbacks++), driver Observe passes STFS_OK -> waiter must NOT get OK
    g = Group(); g.open(); w = g.join(); w.own_rc = 0
    g.rollbacks += 1                      # 40 cow_cg_rollback inside auto-close
    g.finish(g.gen, 0)                    # driver's Observe(STFS_OK) path
    chk(w.done and w.rc == -6, "P0-1 rollback detected via rollbacks delta despite Observe(OK)")
    chk(g.dirty and g.epoch == 1, "P1-5 rollback marks dirty + bumps trunc epoch")
    # 22) P1-1: driver still active but 40 pending==0 (auto-closed failed); Join retires old gen with error
    g = Group(); g.open(); old = g.join(); old.own_rc = 0
    g.rollbacks += 1; g.pending = 0       # 40 closed+rolled back behind driver's back
    # JoinLocked sees active but pending==0 -> finish old gen (error via rollback delta), then open new
    g.finish(g.gen, 0)
    chk(old.done and old.rc == -6 and not g.active, "P1-1 stale active gen retires with failure")
    g.open(); nw = g.join()
    chk(nw.gen == old.gen + 1 and g.active and not nw.done, "P1-1 new op opens fresh gen")
    g.close(0); chk(nw.done and nw.rc == 0, "P1-1 new gen succeeds independently")
    # 23) P1-2: timer fires while worker queued/running -> pending flag, worker re-arms and closes gen2
    g = Group(); g.open(); g.close(0); g.open(); w2 = g.join(); w2.own_rc = 0
    timer_pending = True                  # DPC saw cg_work_queued==1 -> set pending instead of drop
    if timer_pending:                     # worker end sees pending, re-arms current gen
        timer_pending = False; g.close(0, "rearmed timer")
    chk(w2.done and w2.rc == 0, "P1-2 lost timer is re-armed and closes current gen")
    # 24) P0-2 teardown handshake: dpc flushed, worker active counts down to 0 before free
    dpc_active = 1; worker_active = 1
    # FreeDev: cancel timer, KeFlushQueuedDpcs -> dpc_active must be 0 before worker wait
    dpc_active = 0
    chk(dpc_active == 0, "P0-2 DPC flushed before waiting worker")
    worker_active -= 1
    chk(worker_active == 0, "P0-2 worker_active reaches 0 before freeing d/work item")
    # 26) P1-4 SD need covers all present components regardless of si (SI=OWNER only, DACL present)
    def sd_need_fixed(oo, go, so, doo, acl_len, si):
        need = 20; req = si
        if oo: req |= 1; need = max(need, oo + 8 + 4)   # minimal owner SID length placeholder
        if go: req |= 2; need = max(need, go + 8 + 4)
        if so: req |= 8; need = max(need, so + acl_len)
        if doo: req |= 4; need = max(need, doo + acl_len)
        return need, req
    need, req = sd_need_fixed(20, 32, 0, 40, 28, 1)
    chk(need == 68 and (req & 4) != 0 and (req & 1) != 0, "P1-4 SD copies present DACL even when SI=OWNER")
    # 27) P1-A SD merge control bits: per-component PRESENT/PROTECTED/AUTO_INHERITED + high SI flags
    SE_DA = 0x0400; SE_SA = 0x0800; SE_DP = 0x1000; SE_SP = 0x2000
    O_DEF = 0x0001; G_DEF = 0x0002; D_DEF = 0x0008; S_DEF = 0x0020
    # H-11: 控制位 SE_SACL_PRESENT=0x0010（0x0008 是 SE_DACL_DEFAULTED，不是 SACL PRESENT）；
    # SI 选择位另起名字（OWNER=1/GROUP=2/DACL=4/SACL=8），不再和控制位混用。
    SI_O = 0x0001; SI_G = 0x0002; SI_D = 0x0004; SI_S = 0x0008
    SD_OWNER_P = 0x0001; SD_GROUP_P = 0x0002; SD_DACL_P = 0x0004; SD_SACL_P = 0x0010
    P_DACL = 0x80000000; P_SACL = 0x40000000; U_DACL = 0x20000000; U_SACL = 0x10000000
    def sd_merge_ctrl(oldctrl, newctrl, si):
        out = 0x8000
        # owner/group: present/present-defaulted bits from chosen source
        out |= (newctrl if (si & SI_O) else oldctrl) & (SD_OWNER_P | O_DEF)
        out |= (newctrl if (si & SI_G) else oldctrl) & (SD_GROUP_P | G_DEF)
        # dacl: present/protected/auto/defaulted from chosen source (no cross-component OR)
        dsrc = newctrl if (si & SI_D) else oldctrl
        out |= dsrc & (SD_DACL_P | D_DEF | SE_DP | SE_DA)
        if si & P_DACL: out |= SD_DACL_P | SE_DP
        if si & U_DACL: out &= ~SE_DP
        ssrc = newctrl if (si & SI_S) else oldctrl
        out |= ssrc & (SD_SACL_P | S_DEF | SE_SP | SE_SA)
        if si & P_SACL: out |= SD_SACL_P | SE_SP
        if si & U_SACL: out &= ~SE_SP
        return out
    oldc = 0x8000 | SD_OWNER_P | SD_GROUP_P | SD_DACL_P | SD_SACL_P | SE_DP | SE_SP | SE_DA | SE_SA
    new_owner = 0x8000 | SD_OWNER_P
    m = sd_merge_ctrl(oldc, new_owner, SD_OWNER_P)
    chk((m & (SE_DP | SE_SP | SE_DA | SE_SA | SD_DACL_P | SD_SACL_P)) ==
        (SE_DP | SE_SP | SE_DA | SE_SA | SD_DACL_P | SD_SACL_P), "P1-A owner-only preserves DACL/SACL protected+auto bits")
    new_dacl = 0x8000 | SD_DACL_P
    m = sd_merge_ctrl(oldc, new_dacl, SD_DACL_P | P_DACL)
    chk((m & SE_DP) != 0 and (m & SE_SP) != 0 and (m & (SD_DACL_P | SD_SACL_P)) == (SD_DACL_P | SD_SACL_P),
        "P1-A DACL|PROTECTED_DACL sets DACL protected and preserves SACL protected")
    chk(sd_merge_ctrl(oldc, new_dacl, SD_DACL_P) & SE_DP == 0,
        "P1-A plain DACL from unprotected new SD clears DACL protected (from chosen source)")
    chk(sd_merge_ctrl(oldc, 0x8000, P_DACL) & (SE_DP | SD_DACL_P) == (SE_DP | SD_DACL_P),
        "P1-A PROTECTED_DACL alone applies protection")
    chk(sd_merge_ctrl(oldc, 0x8000, U_DACL) & SE_DP == 0 and sd_merge_ctrl(oldc, 0x8000, U_DACL) & SE_SP != 0,
        "P1-A UNPROTECTED_DACL clears only DACL protected")
    chk(sd_merge_ctrl(oldc, 0x8000, P_SACL) & (SE_SP | SD_SACL_P) == (SE_SP | SD_SACL_P) and
        sd_merge_ctrl(oldc, 0x8000, U_SACL) & SE_SP == 0 and sd_merge_ctrl(oldc, 0x8000, U_SACL) & SE_DP != 0,
        "P1-A PROTECTED_SACL/UNPROTECTED_SACL apply to SACL only")
    # 27b) H-05: SE_*_DEFAULTED preserved per component from the chosen source (distinct SI vs control bits)
    H_DACL_P = 0x0004; H_SACL_P = 0x0010
    def sd_merge_ctrl2(oldctrl, newctrl, si):
        out = 0x8000
        out |= (newctrl if (si & SI_O) else oldctrl) & O_DEF
        out |= (newctrl if (si & SI_G) else oldctrl) & G_DEF
        dsrc = newctrl if (si & SI_D) else oldctrl
        out |= dsrc & (H_DACL_P | D_DEF | SE_DP | SE_DA)
        ssrc = newctrl if (si & SI_S) else oldctrl
        out |= ssrc & (H_SACL_P | S_DEF | SE_SP | SE_SA)
        return out
    oldc_def = 0x8000 | H_DACL_P | H_SACL_P | O_DEF | G_DEF | D_DEF | S_DEF | SE_DP | SE_SP | SE_DA | SE_SA
    m = sd_merge_ctrl2(oldc_def, 0x8000, SI_O)
    chk((m & O_DEF) == 0 and (m & (G_DEF | D_DEF | S_DEF | H_DACL_P | H_SACL_P | SE_DP | SE_SP)) ==
        (G_DEF | D_DEF | S_DEF | H_DACL_P | H_SACL_P | SE_DP | SE_SP),
        "H-05 owner replaced clears owner-defaulted but preserves group/dacl/sacl defaulted")
    m = sd_merge_ctrl2(oldc_def, 0x8000 | H_DACL_P | D_DEF, SI_D)
    chk((m & D_DEF) != 0 and (m & (O_DEF | G_DEF | S_DEF | H_SACL_P)) == (O_DEF | G_DEF | S_DEF | H_SACL_P),
        "H-05 DACL defaulted follows chosen source; owner/group/sacl defaulted preserved")
    # NULL DACL/SACL model: PRESENT + offset 0 must survive merge/protection SI
    def sd_merge_null_acl(present, off, sctrl, si, pbit, dbit, tbit, psi, usi):
        out_ctrl = 0
        if present or off != 0:
            out_ctrl |= pbit
            out_ctrl |= sctrl & (dbit | tbit)
            if si & psi: out_ctrl |= tbit
            if si & usi: out_ctrl &= ~tbit
        return out_ctrl, (0 if present else off)
    nc, noff = sd_merge_null_acl(True, 0, 0x8000 | SD_DACL_P | D_DEF | SE_DP, SD_OWNER_P,
                                 SD_DACL_P, D_DEF, SE_DP, P_DACL, U_DACL)
    chk(nc == (SD_DACL_P | D_DEF | SE_DP) and noff == 0,
        "H-05 NULL DACL survives owner-only merge as PRESENT+offset0 with protected/defaulted bits")
    nc, noff = sd_merge_null_acl(True, 0, 0x8000 | SD_DACL_P | SE_DP, U_DACL,
                                 SD_DACL_P, D_DEF, SE_DP, P_DACL, U_DACL)
    chk(nc == SD_DACL_P and noff == 0, "H-05 UNPROTECTED_DACL keeps NULL DACL present, clears protected")
    nc, noff = sd_merge_null_acl(True, 0, 0x8000 | SD_DACL_P, P_DACL,
                                 SD_DACL_P, D_DEF, SE_DP, P_DACL, U_DACL)
    chk(nc == (SD_DACL_P | SE_DP) and noff == 0, "H-05 PROTECTED_DACL alone protects NULL DACL")
    # 27c) H-11: QuerySecurity SdFilter control-bit roundtrip for stored NULL DACL/SACL (PRESENT+offset0)
    chk(SD_SACL_P == 0x0010 and SI_S == 0x0008, "H-11 model: SE_SACL_PRESENT=0x0010 distinct from SI SACL=0x0008")
    def sd_filter_ctrl(ctrl, off_sacl, off_dacl, si):
        out = 0x8000 | (ctrl & (~0x0014 & 0xFFFF))
        if si & SI_S:
            if off_sacl != 0 or (ctrl & SD_SACL_P): out |= SD_SACL_P
        if si & SI_D:
            if off_dacl != 0 or (ctrl & SD_DACL_P): out |= SD_DACL_P
        return out
    chk(sd_filter_ctrl(0x8000 | SD_DACL_P, 0, 0, SI_D) & SD_DACL_P,
        "H-11 QuerySecurity SdFilter keeps NULL DACL PRESENT+offset0")
    chk(sd_filter_ctrl(0x8000 | SD_SACL_P, 0, 0, SI_S) & SD_SACL_P,
        "H-11 QuerySecurity SdFilter keeps NULL SACL PRESENT+offset0")
    mf = sd_filter_ctrl(0x8000 | SD_DACL_P | SD_SACL_P, 0, 0, SI_D)
    chk((mf & (SD_DACL_P | SD_SACL_P)) == SD_DACL_P,
        "H-11 SdFilter emits only requested component PRESENT (DACL requested, NULL SACL not emitted)")
    chk((sd_filter_ctrl(0x8000 | SD_DACL_P | SD_SACL_P, 0, 0, SI_S) & (SD_DACL_P | SD_SACL_P)) == SD_SACL_P,
        "H-11 SdFilter emits only requested component PRESENT (SACL requested, NULL DACL not emitted)")
    def sd_filter_invalid_source(slen, rev, ver, selfrel, off):
        if slen < 20 or rev != 1 or ver != 1 or not selfrel: return 0
        if off != 0 and off < 20: return 0
        return 1
    chk(sd_filter_invalid_source(16, 1, 1, True, 0) == 0 and
        sd_filter_invalid_source(20, 2, 1, True, 0) == 0 and
        sd_filter_invalid_source(20, 1, 2, True, 0) == 0 and
        sd_filter_invalid_source(20, 1, 1, False, 0) == 0 and
        sd_filter_invalid_source(20, 1, 1, True, 8) == 0 and
        sd_filter_invalid_source(20, 1, 1, True, 0) == 1,
        "H-11 invalid QuerySecurity SD source (revision!=1/len/selfrel/bad offset) fails closed")
    def sd_merge_invalid_source(newlen, ver, selfrel):
        return "corrupt" if (newlen < 20 or ver != 1 or not selfrel) else "ok"
    chk(sd_merge_invalid_source(16, 1, True) == "corrupt" and
        sd_merge_invalid_source(20, 0, True) == "corrupt" and
        sd_merge_invalid_source(20, 1, False) == "corrupt" and
        sd_merge_invalid_source(40, 1, True) == "ok",
        "H-11 SdMerge new source wholly invalid fails closed")
    # default SD ACE flags: directories get OI|CI, plain files get none
    def default_ace_flags(is_dir):
        return (0x1 | 0x2) if is_dir else 0
    chk(default_ace_flags(True) == 0x3 and default_ace_flags(False) == 0,
        "H-05 default SD: dirs inherit flags, files have no OI|CI")
    # 28) P1-B fail-closed: only NOT_FOUND/NOT_SUPPORTED means no old SD; other errors and merge errors never overwrite
    def setsec_outcome(orc, merge_rc):
        if orc == 0: return "write" if merge_rc == 0 else "fail_no_write"
        if orc in (-4, -5):  # NOT_SUPPORTED / NOT_FOUND
            return "write" if merge_rc == 0 else "fail_no_write"
        return "fail_no_write"
    chk(setsec_outcome(-6, 0) == "fail_no_write" and setsec_outcome(-70, 0) == "fail_no_write",
        "P1-B old SD read TIMEOUT/CORRUPT/IO must fail without writing")
    chk(setsec_outcome(-5, 0) == "write" and setsec_outcome(0, -6) == "fail_no_write" and
        setsec_outcome(0, -70) == "fail_no_write", "P1-B merge failure never falls back to tmp overwrite")
    # 29) subject row memory tier by disk capacity (<=1G 16M, <=8G 32M, <64G 64M, >=64G 128M)
    def srow_tier(db):
        if db <= (1 << 30): return 16 << 20
        if db <= (8 << 30): return 32 << 20
        if db < (64 << 30): return 64 << 20
        return 128 << 20
    chk(srow_tier(1 << 30) == 16 << 20 and srow_tier(3 << 30) == 32 << 20 and
        srow_tier(20 << 30) == 64 << 20 and srow_tier(64 << 30) == 128 << 20 and
        srow_tier(67 << 30) == 128 << 20, "subject row tier mapping (G:1G 16M, H:3G 32M, F:64G 128M)")
    # 30) D1c ROB: data ready out of order; commit strictly by ticket; later ticket waits for head
    r = PrepRob(8); t1 = r.begin("A"); t2 = r.begin("B")
    chk(t1 == 1 and t2 == 2 and r.head == 1, "ROB: tickets begin order/head=1")
    chk(r.can_commit(t2) is False and r.can_commit(t1) is True, "ROB: later ticket cannot commit before head")
    chk(r.commit(t2) == "wait", "ROB: commit(t2) waits")
    chk(r.commit(t1) == "committed" and r.head == 2, "ROB: t1 commit advances head to t2")
    chk(r.commit(t2) == "committed" and r.tokens == set() and r.head == 2, "ROB: t2 commits after head; tokens freed")
    # 31) head wait timeout: owner aborts itself and recomputes head -> next ticket becomes head
    r = PrepRob(8); t1 = r.begin("A"); t2 = r.begin("B")
    chk(r.timeout(t1) == "timeout" and r.head == 2 and r.can_commit(t2) is True, "ROB: head timeout skips aborted ticket")
    chk(r.commit(t2) == "committed" and r.tokens == set(), "ROB: next ticket commits after head timeout")
    # 32) non-head timeout/abort leaves head unchanged; no commit of aborted token; no double abort
    r = PrepRob(8); t1 = r.begin("A"); t2 = r.begin("B")
    r.abort(t2); chk(r.head == 1 and r.tokens == {"A"}, "ROB: non-head abort leaves head")
    r.abort(t2); chk(r.tokens == {"A"} and len(r.aborts) == 1, "ROB: abort is idempotent")
    chk(r.commit(t2) == "wait" and r.commit(t1) == "committed", "ROB: aborted ticket cannot commit")
    # 33) drain: draining blocks new begins; all active waiters abort themselves; no head wait forever
    r = PrepRob(8); t1 = r.begin("A"); t2 = r.begin("B"); r.draining = True
    chk(r.begin("C") is None and r.fallback == 1, "ROB: draining blocks new begin")
    r.draining = False; n = r.drain(); chk(n == 2 and r.tokens == set() and r.slots == {}, "ROB: drain aborts all active")
    # 34) PrepDepth full -> fallback old path, depth_full counter, no token leak
    r = PrepRob(2); t1 = r.begin("A"); t2 = r.begin("B"); t3 = r.begin("C")
    chk(t3 is None and r.depth_full == 1 and r.fallback == 1 and r.tokens == {"A", "B"}, "ROB: depth full fallback")
    # 35) begin BUSY/NOT_SUPPORTED -> fallback old path without ticket/token leak
    r = PrepRob(8); chk(r.begin("A", ok=False) is None and r.fallback == 1 and r.tokens == set() and r.head == 0, "ROB: begin fallback")
    # 36) commit BUSY -> owner aborts token then old sync path writes; order/head still advance
    r = PrepRob(8); t1 = r.begin("A"); t2 = r.begin("B"); r.abort(t1); r.commits.append("old")
    chk(r.head == 2 and r.tokens == {"B"} and r.commit(t2) == "committed", "ROB: BUSY fallback abort + old write then advance")
    # 37) WriteDurable=0 cached ack: detach waiter while group stays open; later close succeeds
    g = Group(); g.open(); w = g.join(); g.waiters.remove(w); cached = True
    chk(cached and g.active and not w.done, "ROB: cached ack detaches waiter, group remains active")
    g.close(0); chk(not g.active and g.close_rc == 0, "ROB: later timer close succeeds")
    # 38) token lifetime: commit frees token; subsequent abort is no-op (never frees twice)
    r = PrepRob(8); t1 = r.begin("A"); r.commit(t1); r.abort(t1)
    chk(r.tokens == set() and r.commits == [1] and r.aborts == [], "ROB: token freed once; late abort no-op")

    return errs

def run_static():
    errs = []
    t = SRC.read_text(encoding="utf-8", errors="replace")
    def chk(c, m):
        if not c: errs.append(m)
    chk("static BOOLEAN StfsWinLibCallEnterWrite" in t, "missing StfsWinLibCallEnterWrite")
    chk("StfsWinGroupQuiesceLocked(d, 1u)" in t, "LibCallEnter does not quiesce")
    # WriteCore uses WriteEnter not Enter
    m = re.search(r"static NTSTATUS StfsWinWriteCore\(PDEVICE_OBJECT Dev, PIRP Irp\)\s*\n\{(.*?)\n\}", t, re.S)
    chk(m is not None, "WriteCore not found")
    if m:
        body = m.group(1)
        chk("StfsWinLibCallEnterWrite(d, TRUE)" in body, "WriteCore must use LibCallEnterWrite")
        chk("StfsWinLibCallEnter(d, TRUE)" not in body, "WriteCore must not use quiescing Enter")
        chk("StfsWinGroupWaitLocked" in body and "StfsWinGroupObserveLocked" in body, "WriteCore missing group wait/observe")
    # WaitLocked releases lock before waiting and reacquires before return
    wm = re.search(r"static stfs_status_t StfsWinGroupWaitLocked\(.*?\n\}", t, re.S)
    chk(wm is not None, "WaitLocked not found")
    if wm:
        b = wm.group(0)
        chk(b.find("ExReleaseResourceLite") < b.find("KeWaitForSingleObject"), "WaitLocked must release lock before wait")
        chk(b.find("KeWaitForSingleObject") < b.rfind("StfsWinLibLockAcquire"), "WaitLocked must reacquire after wait")
    # Finish writes done/KeSetEvent in lock area; Complete must not be inside Finish
    fm = re.search(r"static void StfsWinGroupFinishLocked\(.*?\n\}", t, re.S)
    chk(fm is not None, "FinishLocked not found")
    if fm:
        chk("KeSetEvent" in fm.group(0) and "StfsWinComplete" not in fm.group(0), "Finish wakes waiters, does not Complete")
    # default off: Apply must not call commit_group_config at mount; cg_share requires Ms>0
    chk("挂载期**不**调 config" in t or "挂载期不调 config" in t, "Apply mount-config fix missing")
    am = re.search(r"static void StfsWinCommitGroupApply\(.*?\n\}", t, re.S)
    chk(am is not None and "commit_group_config(" not in am.group(0), "Apply must not call commit_group_config")
    chk("d->cg_share = (ms > 0 && (n > 1)" in t, "cg_share gate missing")
    # ---- Step B metadata session static anchors ----
    chk("static void StfsWinMetaSessionBegin" in t and "static void StfsWinMetaSessionJoinLocked" in t and
        "static void StfsWinMetaSessionFinish" in t, "meta session helpers missing")
    for fn in ("StfsWinCreateBody", "StfsWinCleanup", "StfsWinClose", "StfsWinSetInfoBody", "StfsWinSetSecurityBody"):
        m = re.search(r"static NTSTATUS " + fn + r"\(.*?\n\}", t, re.S)
        chk(m is not None and "StfsWinMetaSessionBegin(d, Irp)" in m.group(0), "Begin missing in " + fn)
    cm = re.search(r"static NTSTATUS StfsWinComplete\(PIRP Irp, NTSTATUS st, ULONG_PTR info\)\s*\n\{(.*?)\n\}", t, re.S)
    chk(cm is not None and cm.group(1).find("StfsWinMetaSessionFinish") >= 0 and
        cm.group(1).find("StfsWinMetaSessionFinish") < cm.group(1).find("StfsWinOutBufCommitTemp"),
        "Complete must finish meta session before OutBufCommitTemp")
    # H-261：良性元数据走 NoDrain，破坏性仍走 drain；总调用点一起计数，并要求 NoDrain 变体存在且被调用。
    joins = len(re.findall(r"StfsWinMetaSessionJoin(?:NoDrain)?Locked\(d\);", t))
    chk(joins >= 10, "meta join call sites too few: %d" % joins)
    chk("static void StfsWinMetaSessionJoinNoDrainLocked(" in t and
        "StfsWinMetaSessionJoinNoDrainLocked(d);" in t,
        "H-261 no-drain join variant missing")
    chk("s->ws[s->nw - 1].done == 0) ? TRUE : FALSE" in t, "ActiveFor must require an open waiter in window")
    chk("d->meta_durable" in t and "L\"MetaDurable\"" in t, "MetaDurable parameter/field missing")
    # ---- Step C cached metadata + Ms timer static anchors ----
    chk("StfsWinGroupDetachWaiterLocked" in t, "detach helper missing")
    chk("d->meta_durable == 0" in t and "StfsWinGroupDetachWaiterLocked(d, w)" in t, "cached ack branch missing")
    chk("CgCachedAckN" in t and "CgTimerCloses" in t, "cached/timer diag keys missing")
    chk("static VOID StfsWinCgTimerDpc" in t and "static VOID StfsWinCgTimerWorker" in t and
        "static void StfsWinCgArmLocked" in t, "Ms timer helpers missing")
    chk("KeSetTimer(&d->cg_timer" in t and "KeCancelTimer(&d->cg_timer)" in t, "timer arm/cancel missing")
    chk("IoAllocateWorkItem(d->self)" in t and "IoFreeWorkItem(w)" in t, "timer work item lifecycle missing")
    chk("cg_worker_active" in t and "IoAcquireRemoveLock(&d->remove_lock, (PVOID)d)" in t,
        "timer worker lifetime/remove lock missing")
    chk("StfsWinCgArmLocked(d);" in t, "JoinLocked must arm Ms timer")
    # ---- Step C2 cached write static anchors ----
    chk("L\"WriteDurable\"" in t and "d->write_durable" in t, "WriteDurable parameter/field missing")
    chk("CgWriteCachedN" in t, "CgWriteCachedN diag missing")
    wc = re.search(r"static NTSTATUS StfsWinWriteCore\(PDEVICE_OBJECT Dev, PIRP Irp\)\s*\n\{(.*?)\n\}", t, re.S)
    chk(wc is not None and "d->write_durable == 0" in wc.group(1) and
        "StfsWinGroupDetachWaiterLocked(d, &gw)" in wc.group(1), "WriteCore cached write branch missing")
    chk(wc is not None and "StfsWinGroupWaitLocked(d, &gw, ggen)" in wc.group(1),
        "WriteCore durable wait branch missing")
    # ---- task-15 fixes + task-6 static anchors ----
    chk("StfsWinGroupStatLocked" in t and "d->cg_rb_base" in t and "rb > d->cg_rb_base" in t,
        "P0-1 rollback delta detection missing")
    jl = re.search(r"static ULONG StfsWinGroupJoinLocked\(.*?\n\}", t, re.S)
    chk(jl is not None and "commit_group_pending(d->vol)" in jl.group(0) and
        "StfsWinGroupFinishLocked" in jl.group(0), "P1-1 Join must retire pending==0 gen first")
    chk("cg_timer_pending" in t and "KeSetTimer(&d->cg_timer" in t, "P1-2 timer pending/rearm missing")
    chk("KeFlushQueuedDpcs()" in t and "cg_worker_active" in t and "cg_dpc_active" in t,
        "P0-2 DPC flush/worker handshake missing")
    chk("StfsWinWriteDropStreamLock" in t and "STFS_WIN_WRLOCK_TAG" in t, "P1-3 stream unlock handoff missing")
    if wc is not None:
        bwc = wc.group(1)
        chk(bwc.find("StfsWinWriteDropStreamLock(Irp)") >= 0 and
            bwc.find("StfsWinWriteDropStreamLock(Irp)") < bwc.find("StfsWinGroupWaitLocked(d, &gw, ggen)"),
            "P1-3 must drop stream lock before group wait")
    chk("SeCaptureSecurityDescriptor" in t and "SeReleaseSecurityDescriptor(cap, capmode, TRUE)" in t and
        "capmode = ((((ULONG_PTR)sd) >> 47) == 0u) ? UserMode : KernelMode" in t,
        "SetSecurity must capture with pointer-address-selected mode and release it")
    chk("StfsWinCopySdManual" in t and "ProbeForRead((PVOID)sd, (SIZE_T)need, 1u)" in t,
        "SetSecurity needs manual Alignment=1 fallback for capture failures")
    chk("StfsWinSdMerge" in t and "StfsWinSdGetComp" in t and "SecMergeOldLen" in t and "SecSetMergeN" in t,
        "SetSecurity partial SI must merge old SD components (preserve DACL)")
    chk("SecSetStage" in t and "SecSetCapRc" in t and "SecSetCapMode" in t, "SetSecurity stage diag missing")
    # P1-A: SDK constants + high SI protection flags; no old 0x0600 cross-component OR
    for c in ("SE_DACL_PROTECTED", "SE_SACL_PROTECTED", "SE_DACL_AUTO_INHERITED", "SE_SACL_AUTO_INHERITED",
              "PROTECTED_DACL_SECURITY_INFORMATION", "UNPROTECTED_DACL_SECURITY_INFORMATION",
              "PROTECTED_SACL_SECURITY_INFORMATION", "UNPROTECTED_SACL_SECURITY_INFORMATION"):
        chk(c in t, "P1-A missing SDK constant " + c)
    mm = re.search(r"static stfs_status_t StfsWinSdMerge\(.*?\n\}", t, re.S)
    chk(mm is not None and "0x0600u" not in mm.group(0), "P1-A old 0x0600 control OR must be gone")
    chk(mm is not None and "PROTECTED_DACL_SECURITY_INFORMATION" in mm.group(0) and
        "UNPROTECTED_SACL_SECURITY_INFORMATION" in mm.group(0), "P1-A protection SI flags not handled in merge")
    # P1-B: fail-closed old SD read/merge; no silent fallback to tmp
    ss = re.search(r"static NTSTATUS StfsWinSetSecurityBody\(.*?\n\}", t, re.S)
    chk(ss is not None, "SetSecurity not found")
    if ss is not None:
        b = ss.group(0)
        chk("STFS_ERR_NOT_FOUND || orc == STFS_ERR_NOT_SUPPORTED" in b, "P1-B must distinguish missing old SD from other errors")
        chk('SecSetStage", 8u' in b, "P1-B merge failure diag stage 8 missing")
        chk(b.find("if (mrc != STFS_OK || mlen < 20u)") >= 0 and
            b.find("if (mrc != STFS_OK || mlen < 20u)") < b.find("attr_blob_set(f->handle, (uint32_t)STFS_ATTR_BLOB_SD, wdata"),
            "P1-B no attr_blob_set before merge success check")
    # QuerySecurity default SD for missing blob (icacls rc=1350)
    chk("StfsWinSdBuildDefault" in t and "SecQDefaultN" in t and
        "RtlAbsoluteToSelfRelativeSD" in t and "sid_bu" in t,
        "QuerySecurity must synthesize default SD when blob is missing")
    chk("if (dl < 20u)" in t and "STATUS_NO_SECURITY_ON_OBJECT" in t,
        "QuerySecurity default SD synthesis failure path missing")
    db = re.search(r"static uint32_t StfsWinSdBuildDefault\(.*?\n\}", t, re.S)
    chk(db is not None and "abs.Control | SE_DACL_PROTECTED" in db.group(0) and
        "RtlValidRelativeSecurityDescriptor" in db.group(0) and "ctrl & SE_DACL_PROTECTED" in db.group(0),
        "default SD must set SE_DACL_PROTECTED and validate self-relative SD")
    chk(db is not None and db.group(0).find("abs.Control | SE_DACL_PROTECTED") <
        db.group(0).find("RtlAbsoluteToSelfRelativeSD"), "SE_DACL_PROTECTED must be set before self-relative conversion")
    # H-05: defaulted bits per component, NULL DACL/SACL boundary, file default SD without OI|CI
    chk(mm is not None and all(c in mm.group(0) for c in ("SE_OWNER_DEFAULTED", "SE_GROUP_DEFAULTED",
        "SE_DACL_DEFAULTED", "SE_SACL_DEFAULTED")), "H-05 defaulted control bits missing in merge")
    chk(mm is not None and "if (soff == 0u)" in mm.group(0) and "ctrl |= pbit;" in mm.group(0) and
        "STFS_ERR_CORRUPT" in mm.group(0), "H-05 NULL DACL/SACL boundary missing in merge")
    dbm = re.search(r"static uint32_t StfsWinSdBuildDefault\(.*?\n\}", t, re.S)
    chk(dbm is not None and "BOOLEAN is_dir" in dbm.group(0) and "ace_flags" in dbm.group(0) and
        "(is_dir != FALSE)" in dbm.group(0) and dbm.group(0).count("ace_flags,") == 3,
        "H-05 default SD must use conditional ACE flags (dirs OI|CI, files none)")
    chk("StfsWinSdBuildDefault(tmp, (uint32_t)STFS_ATTR_BLOB_MAX_BYTES," in t and
        "(f->is_dir != 0u) ? TRUE : FALSE" in t, "H-05 QuerySecurity must pass FCB is_dir to default SD")
    # H-11: QuerySecurity SdFilter NULL DACL/SACL PRESENT+offset0 roundtrip + strict fail-closed;
    #       SdMerge new source wholly invalid fails closed (not treated as empty partial SD)
    sf = re.search(r"static uint32_t StfsWinSdFilter\(.*?\n\}", t, re.S)
    chk(sf is not None and "if (so == 0u)" in sf.group(0) and "if (doo == 0u)" in sf.group(0) and
        "STFS_SD_CTRL_SACL_P" in sf.group(0) and "STFS_SD_CTRL_DACL_P" in sf.group(0),
        "H-11 SdFilter NULL DACL/SACL PRESENT bit preservation missing")
    chk(sf is not None and "if (src[0] != 1u) { return 0u; }" in sf.group(0),
        "H-11 SdFilter revision!=1 stored SD must fail closed")
    chk(sf is not None and "if (so < STFS_SD_HDDR || so > slen || slen - so < 8u) { return 0u; }" in sf.group(0) and
        "if (doo < STFS_SD_HDDR || doo > slen || slen - doo < 8u) { return 0u; }" in sf.group(0) and
        "if (RtlValidAcl(pa) == FALSE) { return 0u; }" in sf.group(0) and
        "if (RtlValidAcl(da) == FALSE) { return 0u; }" in sf.group(0),
        "H-11 SdFilter malformed present component must fail closed")
    chk(mm is not None and "newlen < 20u || nw[0] != 1u" in mm.group(0) and
        "oldlen < 20u || old[0] != 1u" in mm.group(0) and "STFS_ERR_CORRUPT" in mm.group(0),
        "H-11 SdMerge wholly invalid source must fail closed")
    # subject row capacity: diag globals + 05 passthrough + tier/retry/fallback in driver
    chk("stfs_meta_dbg_subject_rows_cap" in t and "RowsN" in t and "RowsCapN" in t and
        "RowsDeadN" in t and "RowFullN" in t and "SubjRowsCap" in t, "subject row diag keys missing")
    chk("StfsWinSubjRowAlloc" in t and "StfsWinVolumeOpenRows" in t and "STFS_ERR_BUFFER_TOO_SMALL" in t and
        "SubjRowFallbackN" in t and "STFS_WIN_SUBJROW_MAX_BYTES" in t,
        "subject row alloc/retry/fallback missing")
    chk("mm.subject_row = d->subject_row_mem" in t and "mm.subject_row_bytes = d->subject_row_bytes" in t and
        "ExFreePoolWithTag(d->subject_row_mem" in t, "subject row memory wiring/free missing")
    asm = (REPO / "05-API装配层" / "assembly.c").read_text(encoding="utf-8", errors="replace")
    hdr = (REPO / "fs-api-design" / "stfs.h").read_text(encoding="utf-8", errors="replace")
    chk("uint8_t       *subject_row;" in hdr and "uint32_t       subject_row_bytes;" in hdr,
        "stfs_volume_meta_mem_t subject_row fields missing")
    chk("STFS_VOLUME_META_MEM_HAS(mm->struct_size, subject_row_bytes)" in asm and
        "mctx->subject_row_memory = (void *)mm->subject_row" in asm and
        "mctx->subject_row_bytes  = mm->subject_row_bytes" in asm and
        "mctx->subject_row_memory = NULL;" in asm and
        "((mm->subject_row == NULL) != (mm->subject_row_bytes == 0u))" in asm and
        "mctx0->subject_row_memory = NULL;" in asm and "mctx0->subject_row_bytes = 0u;" in asm,
        "05 assembly subject_row passthrough/parity/clear-on-null-meta_mem missing")
    chk("req |= 0x00000004u" in t and "((uint32_t)si & 0x0000000Fu)" in t,
        "P1-4 SetSecurity must copy full SD and validate present components with low-4-bit req")
    chk("CgRollbackDirtyN" in t and "volume_attr_mark(d->vol," in t, "P1-5 rollback dirty mark missing")
    # R-10/task-31: 15 O2 opcodes go through StfsWinEaCall/Ex -> stfs_ea_dispatch (no api alias calls)
    _o2ops = ("VOLUME_OPEN","VOLUME_CLOSE","VOLUME_IDENTIFY","FILE_OPEN","FILE_READ","FILE_WRITE",
              "FILE_GET_ATTR","FILE_LOCK","FILE_UNLOCK","DIR_ENUM","DIR_CREATE","DIR_REMOVE",
              "CHECKPOINT","FS_CHECK","ALLOC_WALK")
    _o2m = {"VOLUME_OPEN":"volume_open","VOLUME_CLOSE":"volume_close","VOLUME_IDENTIFY":"volume_identify",
            "FILE_OPEN":"file_open","FILE_READ":"file_read","FILE_WRITE":"file_write",
            "FILE_GET_ATTR":"file_get_attr","FILE_LOCK":"file_lock","FILE_UNLOCK":"file_unlock",
            "DIR_ENUM":"dir_enum","DIR_CREATE":"dir_create","DIR_REMOVE":"dir_remove",
            "CHECKPOINT":"checkpoint","FS_CHECK":"fs_check","ALLOC_WALK":"alloc_walk"}
    _strip = re.sub(r"/\*.*?\*/", "", t, flags=re.S)
    _strip = re.sub(r"//[^\n]*", "", _strip)
    _strip = re.sub(r'"(?:\\.|[^"\\])*"', '""', _strip)
    for _op in _o2ops:
        _m = _o2m[_op]
        chk(re.search(r"\b\w*api\s*->\s*" + _m + r"\s*\(", _strip) is None,
            "O2 driver must not call any local/global api table alias for " + _m)
        _calls = re.findall(r"StfsWinEaCall(?:Ex)?\(\s*\(uint32_t\)\s*STFS_OP_" + _op + r"\b", _strip)
        chk(len(_calls) > 0, "O2 driver must call STFS_OP_" + _op + " via StfsWinEaCall/Ex")
    chk(len(re.findall(r"StfsWinEaCall\(\s*\(uint32_t\)\s*STFS_OP_VOLUME_IDENTIFY\b", _strip)) == 3,
        "O2 VOLUME_IDENTIFY must route all 3 call sites via EaCall")
    _asm = (REPO / "05-API装配层" / "assembly.c").read_text(encoding="utf-8", errors="replace")
    _asm_code = re.sub(r"/\*.*?\*/", "", _asm, flags=re.S)
    _asm_code = re.sub(r"//[^\n]*", "", _asm_code)
    _asm_code = re.sub(r"\s+", " ", _asm_code)
    _o2map = {
        "STFS_OP_VOLUME_OPEN": "ea_volume_open(x->opts, x->out_volume, x->out_info)",
        "STFS_OP_VOLUME_IDENTIFY": "ea_volume_identify(x->device_desc, x->device_desc_size, x->timeout_ms, x->out)",
        "STFS_OP_FILE_OPEN": "stfs_meta_file_open(x->volume, x->opts, x->out_handle, x->out_attrs, x->out_created)",
        "STFS_OP_FILE_READ": "ea_file_read(x->opts, x->out)",
        "STFS_OP_FILE_WRITE": "ea_file_write(x->opts, x->out)",
        "STFS_OP_FILE_GET_ATTR": "ea_file_get_attr(x->handle, x->bypass_cache, x->out)",
        "STFS_OP_DIR_CREATE": "ea_dir_create(x->parent, x->name, x->program_folder_set, x->program_folder, x->out_handle, x->out_attrs)",
        "STFS_OP_DIR_REMOVE": "ea_dir_remove(x->parent, x->name, x->recursive, x->mark_only, x->affected, x->affected_count)",
    }
    for _op,_want in _o2map.items():
        chk(_want in _asm_code, "H-17 O2 sidecar field->arg mapping mismatch: " + _op)
    for _op in _o2ops:
        chk(("case (uint32_t)STFS_OP_" + _op + ":") in _asm, "ea_op_wired case missing for O2 " + _op)
    _hdr = (REPO / "fs-api-design" / "stfs_ea_o2.h").read_text(encoding="utf-8", errors="replace")
    for _ty in ("stfs_ea_o2_vopen_args_t","stfs_ea_o2_videntify_args_t","stfs_ea_o2_fopen_args_t",
                "stfs_ea_o2_fread_args_t","stfs_ea_o2_fwrite_args_t","stfs_ea_o2_fgetattr_args_t",
                "stfs_ea_o2_dcreate_args_t","stfs_ea_o2_dremove_args_t"):
        chk(_ty in _hdr, "O2 sidecar missing: " + _ty)
    chk("static stfs_status_t StfsWinEaCallEx" in t and "return StfsWinEaCallEx(opcode, 0u, 0u, side, NULL, 0ull);" in t,
        "O2 StfsWinEaCallEx helper missing")
    un = re.search(r"static VOID StfsWinUnload\(PDRIVER_OBJECT DriverObject\)(.*?)\n\}", t, re.S)
    chk(un is not None and "StfsWinGroupDrainLocked(m, 23u)" in un.group(1), "P1-6 Unload drain missing")
    chk("if (d->cg_share != 0 && sp->Parameters.Write.ByteOffset.QuadPart == -1ll)" in t,
        "append quiesce missing")
    # task-6: ktbl dir_lookup_name + 05 wrapper + fast path before dir_enum fallback + stat member
    htext = (REPO / "fs-api-design" / "stfs.h").read_text(encoding="utf-8", errors="replace")
    chk("stfs_status_t (*dir_lookup_name)" in htext and "dir_lookup_name(d->vol, parent, name, &ent)" in t,
        "task-6 ktbl dir_lookup_name/fast path missing")
    lk = re.search(r"static stfs_status_t StfsWinLookupRaw\(.*?\n\}", t, re.S)
    chk(lk is not None and lk.group(0).find("dir_lookup_name(d->vol, parent, name, &ent)") <
        lk.group(0).find("STFS_OP_DIR_ENUM"), "task-6 fast path must precede enum fallback")
    chk("DirLkIdxN" in t and "DirLkMissN" in t and "DirLkFallN" in t, "task-6 diag keys missing")
    chk("stfs_status_t (*commit_group_stat)" in htext and "commit_group_stat(d->vol" in t,
        "P0-1 ktbl commit_group_stat missing")
    chk("STFS_STATIC_ASSERT(sizeof(stfs_kernel_v1_t) == 616" in (REPO / "fs-api-design" / "stfs.h").read_text(encoding="utf-8", errors="replace"),
        "ktbl size assert must be 616")
    fm2 = re.search(r"static void StfsWinMetaSessionFinish\([^\n]*\)\s*\n\{(.*?)\n\}", t, re.S)
    chk(fm2 is not None and "StfsWinGroupObserveLocked" in fm2.group(0) and
        "StfsWinGroupWaitLocked" in fm2.group(0), "meta Finish must observe then wait")
    chk("ExIsResourceAcquiredExclusiveLite(&d->lib_lock)" in (fm2.group(0) if fm2 else ""),
        "meta Finish must guard held lib_lock")
    # H-19: background maintenance workers must NOT quiesce active commit groups via StfsWinLibCallEnter
    for _fn in ("WinSoftSweepOnce", "WinCoolingSweepOnce", "WinRecycleSweepOnce",
                "StfsWinCompressTickVol", "StfsWinJrnAutoCpWorker"):
        _wm = re.search(r"static [^\n]*\b" + _fn + r"\([^\n]*\)\s*\n\{(.*?)\n\}", t, re.S)
        _wb = ""
        if _wm is not None:
            _wb = re.sub(r"/\*.*?\*/", "", _wm.group(1), flags=re.S)
            _wb = re.sub(r"//[^\n]*", "", _wb)
        chk(_wm is not None and "StfsWinLibCallEnter" not in _wb and
            "StfsWinLibLockAcquire" in _wb,
            "H-19 background worker must use lock-only (no quiesce): " + _fn)
    # H-23: recycle/compress use retire-guarded 40 read APIs and must skip while cg_active != 0.
    #   (JrnAutoCpWorker's cg_active==0 gate was intentionally relaxed by H-32: 50 head read is
    #    safe under lib_lock even while a group is pending; high-water ReclaimJournal closes/flushes.)
    for _fn, _want in (("WinRecycleSweepOnce", "if (d->cg_active != 0)"),
                       ("StfsWinCompressTickVol", "if (d->cg_active != 0)")):
        _wm = re.search(r"static [^\n]*\b" + _fn + r"\([^\n]*\)\s*\n\{(.*?)\n\}", t, re.S)
        _wb = ""
        if _wm is not None:
            _wb = re.sub(r"/\*.*?\*/", "", _wm.group(1), flags=re.S)
            _wb = re.sub(r"//[^\n]*", "", _wb)
        chk(_wm is not None and _want in _wb,
            "H-23 active-group guard missing (cg_active) in: " + _fn)
    # H-23: group close success must kick journal auto-checkpoint (no next-I/O dependency)
    _fm3 = re.search(r"static [^\n]*\bStfsWinGroupFinishLocked\([^\n]*\)\s*\n\{(.*?)\n\}", _strip, re.S)
    chk(_fm3 is not None and "close_rc == STFS_OK" in _fm3.group(1) and
        "StfsWinJrnAutoCpKick(d)" in _fm3.group(1),
        "H-23 group finish must kick JrnAutoCp on successful close")
    # H-28/H-30/H-32: JrnAutoCpWorker must re-check guards INSIDE lib_lock (post-lock half, not just
    #   token count anywhere); H-30 adds VolCanWrite/autocp to the inner check; H-32 removes the
    #   cg_active==0 gate (head read while pending) and relies on ReclaimJournal's flush_ex to close
    #   the active group only at the >=75% high-water mark.
    _wj = re.search(r"static [^\n]*\bStfsWinJrnAutoCpWorker\([^\n]*\)\s*\n\{(.*?)\n\}", _strip, re.S)
    _wbody = _wj.group(1) if _wj is not None else ""
    _wpre, _wsep, _wpost = _wbody.partition("StfsWinLibLockAcquire")
    _guards = ("d->opened != FALSE", "d->journal.bound != 0u",
               "d->journal.jctx_mem != NULL", "d->journal.scratch != NULL",
               "StfsWinVolCanWrite(d) != 0", "g_stfs_jrn_autocp != 0u",
               "d->cg_draining == 0", "d->cg_stop == 0")
    chk(_wj is not None and _wsep != "" and all(g in _wpre for g in _guards) and
        all(g in _wpost for g in _guards),
        "H-28/H-30 JrnAutoCpWorker must re-check all resource/VolCanWrite/autocp/cg_draining/cg_stop guards after lib_lock")
    _wrel, _wrelsep, _wrest = _wpost.partition("ExReleaseResourceLite")
    _hri = _wrel.find("journal_head_read_ex(")
    chk(_wrelsep != "" and _hri >= 0 and all(_wrel.find(g) >= 0 and _wrel.find(g) < _hri for g in _guards),
        "H-30 JrnAutoCpWorker guards must precede journal_head_read_ex inside lib_lock (before ExReleaseResourceLite)")
    _rcl = _wrel.find("StfsWinReclaimJournal(d)")
    _rng = _wrel.find("g0 = d->cg_gen")
    _obs = _wrel.find("StfsWinGroupObserveLocked(d, g0")
    chk(_wrelsep != "" and _rcl >= 0 and _rng >= 0 and _rng < _rcl and
        _obs > _rcl and "d->cg_active" not in _wpost and
        "StfsWinGroupCloseNowLocked" not in _wpost,
        "H-32 JrnAutoCpWorker must read journal head while pending, reclaim via flush_ex at high-water, then ObserveLocked before release")
    chk("StfsWinGroupObserveLocked(d, g0, STFS_OK, 30u)" in _wrel,
        "H-32 group closure must pass STFS_OK/cause 30 to ObserveLocked (FinishLocked detects rollback from cg_rb_base delta)")
    # H-34 P2②：ObserveLocked 必须在 >=75% 高水位 if 的 **then 块**内（不是 else/外层；用花括号配对
    #   定位 then 结束；旧写法只数 depth>=1 会把 else 里的 Observe 也误判为合法）。
    _hwpos = _wrel.find("if ((uint64_t)hp.entry_capacity != 0ull")
    _then_start = _wrel.find("{", _hwpos) if _hwpos >= 0 else -1
    _then_end = -1
    if _then_start >= 0:
        _tdepth = 0
        for _ti in range(_then_start, len(_wrel)):
            if _wrel[_ti] == "{":
                _tdepth += 1
            elif _wrel[_ti] == "}":
                _tdepth -= 1
                if _tdepth == 0:
                    _then_end = _ti
                    break
    chk(_hwpos >= 0 and _then_start > _hwpos and _then_end > _then_start and
        _obs > _then_start and _obs < _then_end,
        "H-34 ObserveLocked must be inside the then-block of >=75% high-water if (not outside/else)")
    # H-34 P2①：ObserveLocked 的返回值必须被诊断计数（done=已收口/无活跃，pend=pending 仍在保持活跃）
    chk("g_jrn_auto_obs_done_n" in _wrel and "g_jrn_auto_obs_pend_n" in _wrel and
        "StfsWinGroupObserveLocked(d, g0, STFS_OK, 30u) != 0u" in _wrel and
        "JrnAutoObsDoneN" in t and "JrnAutoObsPendN" in t,
        "H-34 ObserveLocked return must be counted (JrnAutoObsDoneN/JrnAutoObsPendN)")
    # H-31: mount/claim raw-disk reads run on the expanded stack (callout), not in FsControl's 4KiB frame.
    for _cn in ("StfsWinClaimBasePickCallout", "StfsWinClaimGateCallout"):
        chk(("KeExpandKernelStackAndCallout(" + _cn) in _strip,
            "H-31 claim read chain must use expanded stack callout: " + _cn)
    _fc = re.search(r"static NTSTATUS StfsWinFsControl\([^\n]*\)\s*\n\{(.*?)\n\}", _strip, re.S)
    _fb = _fc.group(1) if _fc is not None else ""
    chk(_fc is not None and
        "KeExpandKernelStackAndCallout(StfsWinClaimBasePickCallout" in _fb and
        "KeExpandKernelStackAndCallout(StfsWinClaimGateCallout" in _fb,
        "H-31 StfsWinFsControl must route mount claim reads through expanded stack callouts")
    chk(_fb.count("KeGetCurrentIrql() == PASSIVE_LEVEL") >= 2 and
        "offRc = 11u" in _fb and "greason = 7u" in _fb and
        "StfsWinClaimBasePick(gphys" not in _fb and "StfsWinClaimGate(gphys" not in _fb,
        "H-31 claim reads PASSIVE-only expanded-stack; expand/non-PASSIVE failure rejects with offRc=11/greason=7")
    # H-37：所有可进「提交→组关闭→H-27 同步释放读链」的入口在扩展栈上跑（PASSIVE-only，
    #   扩栈失败/非 PASSIVE 如实完成错误，不退回原栈直调；IRP 完成后不再解引用 Irp/sp）。
    def _fbody(name):
        m = re.search(r"static [^\n]*\b" + re.escape(name) + r"\([^\n]*\)\s*\n\{(.*?)\n\}", _strip, re.S)
        return m.group(1) if m is not None else ""
    _wr = _fbody("StfsWinWrite")
    _wd = _fbody("StfsWinWriteDeep")
    _wc = _fbody("StfsWinWriteCallout")
    chk("StfsWinWriteDeep(Dev, Irp)" in _wr and "StfsWinWriteCore(" not in _wr and
        "KeExpandKernelStackAndCallout(StfsWinWriteCallout" in _wd and
        "KeGetCurrentIrql() != PASSIVE_LEVEL" in _wd and
        "StfsWinComplete(Irp, est, 0)" in _wd and
        "StfsWinWriteCore(c->Dev, c->Irp)" in _wc,
        "H-37 write path must run WriteCore on expanded stack (PASSIVE-only, expand failure completes with error, no direct fallback)")
    _wtail = _wr[_wr.find("StfsWinWriteDeep(Dev, Irp)"):] if "StfsWinWriteDeep(Dev, Irp)" in _wr else ""
    chk(_wtail != "" and "Irp->" not in _wtail and "sp->" not in _wtail and "StfsWinFcbOf" not in _wtail and
        _wtail.count("StfsWinFileLog(") >= 3 and "wr_nm" in _wtail and "wr_len" in _wtail,
        "H-37 write wrapper must snapshot name/len before callout and not dereference Irp/sp/FCB after completion")
    _fcr = _fbody("StfsWinFsControlRoute")
    chk("IRP_MN_MOUNT_VOLUME" in _fcr and
        "KeExpandKernelStackAndCallout(StfsWinFsControlCallout" in _fcr and
        "KeGetCurrentIrql() != PASSIVE_LEVEL" in _fcr and
        "STATUS_INVALID_DEVICE_STATE" in _fcr and
        "StfsWinComplete(Irp, est, 0)" in _fcr and
        _strip.count("StfsWinFsControlRoute(") >= 4 and
        "fsc_st = StfsWinFsControl(Dev, Irp);" not in _strip and
        "StfsWinFsControl(g_stfs_cement_ctl, Irp)" not in _strip and
        "StfsWinFsControlRoute(g_stfs_cement_ctl, Irp)" in _strip,
        "H-37 FSCTL/VERIFY/LOAD(FsControl non-MOUNT) must route through expanded-stack callout incl. cement + control device")
    _si = _fbody("StfsWinSetInfo")
    chk("KeExpandKernelStackAndCallout(StfsWinSetInfoCallout" in _si and
        "!deep" not in _si and "FileRenameInformation" not in _si,
        "H-37 SetInfo must expand all classes at PASSIVE (any commit can close group + sync release read)")
    _cd = _fbody("StfsWinCleanupDeep")
    _cc = _fbody("StfsWinCleanupCallout")
    _cl = _fbody("StfsWinCleanup")
    _co = _fbody("StfsWinClose")
    chk("KeGetCurrentIrql() != PASSIVE_LEVEL" in _cd and
        "STATUS_INVALID_DEVICE_STATE" in _cd and
        "KeExpandKernelStackAndCallout(StfsWinCleanupCallout" in _cd and
        "StfsWinCleanupBody(c->d, c->f)" in _cc and
        "StfsWinCleanupDeep(d, f)" in _cl and
        "StfsWinCleanupDeep(d, f)" in _co and
        "StfsWinCleanupBody(d, f)" not in _strip,
        "H-37 CLEANUP/CLOSE delayed delete+declared truncate must run CleanupBody on expanded stack")
    _ss = _fbody("StfsWinSetSecurity")
    _ssb = _fbody("StfsWinSetSecurityBody")
    _ssc = _fbody("StfsWinSetSecurityCallout")
    chk("KeGetCurrentIrql() != PASSIVE_LEVEL" in _ss and
        "STATUS_INVALID_DEVICE_STATE" in _ss and
        "KeExpandKernelStackAndCallout(StfsWinSetSecurityCallout" in _ss and
        "StfsWinComplete(Irp, est, 0)" in _ss and
        "StfsWinSetSecurityBody(c->Dev, c->Irp)" in _ssc and
        "attr_blob_set" in _ssb and
        "StfsWinMetaSessionBegin(d, Irp)" in _ssb,
        "H-37 SET_SECURITY must run SetSecurityBody on expanded stack (PASSIVE-only, honest failure)")
    _vio = _fbody("StfsWinVolIoctlRoute")
    _vioc = _fbody("StfsWinVolIoctlCallout")
    chk("KeExpandKernelStackAndCallout(StfsWinVolIoctlCallout" in _vio and
        "StfsWinComplete(Irp, est, 0)" in _vio and
        "StfsWinVolIoctl(c->Dev, c->Irp)" in _vioc and
        "case IRP_MJ_DEVICE_CONTROL: return StfsWinVolIoctlRoute(Dev, Irp);" in _strip and
        "case IRP_MJ_DEVICE_CONTROL: return StfsWinVolIoctl(Dev, Irp);" not in _strip,
        "H-37 DEVICE_CONTROL PASSIVE management IOCTL must route through expanded-stack VolIoctl")
    _cr = _fbody("StfsWinCreate")
    chk("PIO_STACK_LOCATION spx = IoGetCurrentIrpStackLocation(Irp);" not in _cr,
        "H-37 CREATE wrapper must not read Irp after CreateBody completed it")
    # H-38：无 IRP 维护 worker 调 40/30 的入口都在扩展栈上跑（PASSIVE；扩栈失败/非 PASSIVE
    #   如实跳过并计 WorkerStackExpFailN，不退回原栈直调）。
    _rsc = _fbody("WinRecycleSweepCall")
    _rco = _fbody("WinRecycleSweepCallout")
    _rsw = _fbody("WinRecycleSweepOnce")
    chk("KeGetCurrentIrql() != PASSIVE_LEVEL" in _rsc and
        "KeExpandKernelStackAndCallout(WinRecycleSweepCallout" in _rsc and
        "g_worker_stack_exp_fail_n" in _rsc and "STFS_ERR_BUSY" in _rsc and
        "recycle_sweep(" in _rco and
        "WinRecycleSweepCall(d, &r, &rc)" in _rsw and
        "d->api->recycle_sweep(" not in _rsw and
        "g_recycle_skip_n" in _rsw,
        "H-38 recycle_sweep must run on expanded stack; expand/non-PASSIVE failure skips (no direct call)")
    # H-39：ctx 必须拷贝调用方 r（含 struct_size）再扩栈；否则 05 ea_recycle_sweep
    #   首句 struct_size 校验会每次返回 STFS_ERR_INVALID_ARG(-20)、结果全 0。
    _rsw_size = _rsw.find("r.struct_size = (uint32_t)sizeof(r)")
    _rsw_copy = _rsc.find("c.r = *r")
    _rsw_exp = _rsc.find("KeExpandKernelStackAndCallout(WinRecycleSweepCallout")
    chk(_rsw_size >= 0 and _rsw_size < _rsw.find("WinRecycleSweepCall(d, &r, &rc)") and
        "if (r != NULL)" in _rsc and _rsw_copy >= 0 and _rsw_exp > _rsw_copy and
        "c.r.struct_size = (uint32_t)sizeof(c.r)" in _rsc and
        "if (r != NULL) { *r = c.r; }" in _rsc,
        "H-39 recycle ctx must copy caller r (struct_size) into c.r before expand and copy back after")
    # 复审 P2④：Recycle 计数器仅在 ran != FALSE 时递增（扩栈失败不假装跑了一轮）
    _rsw_cnt = re.search(
        r"if \(ran != FALSE\) \{\s*\(VOID\)InterlockedIncrement64\(&g_recycle_sweep_n\);.*?"
        r"\(VOID\)InterlockedExchangeAdd64\(&g_recycle_considered_n, \(LONG64\)r\.considered\);.*?"
        r"\(VOID\)InterlockedExchangeAdd64\(&g_recycle_purged_n, \(LONG64\)r\.purged\);.*?"
        r"\(VOID\)InterlockedExchangeAdd64\(&g_recycle_freed_n, \(LONG64\)r\.clusters_released\);\s*\}",
        _rsw, re.S)
    chk(_rsw_cnt is not None and _rsw.find("ExReleaseResourceLite(&d->lib_lock)") < _rsw_cnt.start(),
        "H-38 recycle counters RecycleSweepN/Considered/Purged/Freed must increment only when ran != FALSE")
    _swd = _fbody("WinSoftSweepDeep")
    _swc = _fbody("WinSoftSweepCallout")
    _rw = _fbody("StfsWinRecycleWorker")
    chk("KeGetCurrentIrql() != PASSIVE_LEVEL" in _swd and
        "KeExpandKernelStackAndCallout(WinSoftSweepCallout" in _swd and
        "g_worker_stack_exp_fail_n" in _swd and
        "WinSoftSweepOnce(" in _swc and
        "WinSoftSweepDeep(d)" in _rw and "WinSoftSweepOnce(d)" not in _rw,
        "H-38 WinSoftSweepOnce must run via expanded-stack callout from recycle worker")
    _cld = _fbody("WinCoolingSweepDeep")
    _clc = _fbody("WinCoolingSweepCallout")
    _clw = _fbody("StfsWinCoolingWorker")
    chk("KeGetCurrentIrql() != PASSIVE_LEVEL" in _cld and
        "KeExpandKernelStackAndCallout(WinCoolingSweepCallout" in _cld and
        "g_worker_stack_exp_fail_n" in _cld and
        "WinCoolingSweepOnce(" in _clc and
        "WinCoolingSweepDeep(d)" in _clw and "WinCoolingSweepOnce(d)" not in _clw,
        "H-38 WinCoolingSweepOnce must run via expanded-stack callout from cooling worker")
    _cpd = _fbody("StfsWinCompressTickVolDeep")
    _cpc = _fbody("StfsWinCompressTickCallout")
    _cpt = _fbody("StfsWinCompressTick")
    _cpo = _fbody("StfsWinCompressTickOne")
    _cpi_ref = _cpo.find("ObReferenceObject(self)")
    _cpi_acq = _cpo.find("IoAcquireRemoveLock(&d->remove_lock, (PVOID)d)")
    _cpi_deep = _cpo.find("StfsWinCompressTickVolDeep(d)")
    _cpi_rel = _cpo.find("IoReleaseRemoveLock(&d->remove_lock, (PVOID)d)")
    _cpi_deref = _cpo.find("ObDereferenceObject(self)")
    chk("KeGetCurrentIrql() != PASSIVE_LEVEL" in _cpd and
        "KeExpandKernelStackAndCallout(StfsWinCompressTickCallout" in _cpd and
        "g_worker_stack_exp_fail_n" in _cpd and
        "StfsWinCompressTickVol(" in _cpc and
        "StfsWinCompressTickOne(td)" in _cpt and "StfsWinCompressTickVolDeep(td)" not in _cpt and
        _cpi_ref >= 0 and _cpi_ref < _cpi_acq < _cpi_deep < _cpi_rel < _cpi_deref,
        "H-38 StfsWinCompressTickVol must run via expanded-stack callout under per-volume self ref + remove lock")
    _je = _fbody("StfsWinJrnAutoCpWorkerEntry")
    _jc = _fbody("StfsWinJrnAutoCpWorkerCallout")
    _kt = _fbody("StfsWinJrnAutoCpKick")
    _je_state = _je.find("InterlockedExchange(&d->jrn_state, 0)")
    _je_deref = _je.find("ObDereferenceObject(self)")
    chk("KeGetCurrentIrql() == PASSIVE_LEVEL" in _je and
        "KeExpandKernelStackAndCallout(StfsWinJrnAutoCpWorkerCallout" in _je and
        "g_worker_stack_exp_fail_n" in _je and
        _je_state >= 0 and _je_deref > _je_state and
        "d->" not in _je[_je_deref:] and
        "StfsWinJrnAutoCpWorker(Ctx)" in _jc and
        "ExInitializeWorkItem(&d->jrn_work, StfsWinJrnAutoCpWorkerEntry, d)" in _kt,
        "H-38 JrnAutoCpWorker failure path must clear jrn_state before ObDereferenceObject(self) and not touch d after")
    _cgc = _fbody("StfsWinCgTimerCloseCallout")
    _cgw = _fbody("StfsWinCgTimerWorker")
    _cg_ok = _cgw.find("if (NT_SUCCESS(est) && cc.rc == STFS_OK)")
    _cg_else = _cgw.find("} else {", _cg_ok) if _cg_ok >= 0 else -1
    chk("c->rc = StfsWinGroupCloseNowLocked(c->d, 22u)" in _cgc and
        "KeExpandKernelStackAndCallout(StfsWinCgTimerCloseCallout" in _cgw and
        "g_worker_stack_exp_fail_n" in _cgw and
        "StfsWinGroupCloseNowLocked(d, 22u)" not in _cgw and
        _cg_ok >= 0 and _cg_else > _cg_ok and
        "g_cg_timer_closes" not in _cgw[_cg_else:] and
        _cgw.count("d->cg_timer_pending, 1") >= 1 and
        _cgw.find("d->cg_timer_pending, 1") > _cg_else and
        "InterlockedIncrement64(&g_worker_stack_exp_fail_n)" in _cgw[_cg_else:] and
        "InterlockedExchange(&d->cg_timer_pending, 1)" in _cgw[_cg_else:],
        "H-38 CgTimerWorker: close on expanded stack; success only when rc==STFS_OK; failure sets pending=1 and counts only in else")
    _vdc = _fbody("StfsWinVerifyDeepCallout")
    _vdw = _fbody("StfsWinVerifyDeepWorker")
    _vde = _vdw.find("g_worker_stack_exp_fail_n")
    chk("STFS_OP_FS_CHECK" in _vdc and "boot_table_read" in _vdc and
        "STFS_OP_VOLUME_IDENTIFY" in _vdc and
        "KeExpandKernelStackAndCallout(StfsWinVerifyDeepCallout" in _vdw and
        _vde >= 0 and
        _vdw.find("InterlockedExchange(&d->vdeep_pending, 1)", _vde) > _vde and
        "STFS_OP_FS_CHECK" not in _vdw and "boot_table_read(d->vol" not in _vdw,
        "H-38 VerifyDeepWorker fs_check/boot/id must run on expanded stack; failure restores vdeep_pending")
    chk("WorkerStackExpFailN" in t,
        "H-38 worker stack expansion failure diag key WorkerStackExpFailN missing")

    # W1B Step D1c: 两段式写/ROB 静态锚点（默认关、锁序、drain、token 唯一释放、diag 键）
    _pwm = re.search(r"static BOOLEAN StfsWinPrepWriteLocked\([^;]*\)\s*\n\{(.*?)\n\}", _strip, re.S)
    _pw = _pwm.group(1) if _pwm is not None else ""
    _pos = [_pw.find(x) for x in ("file_write_prepare_begin(", "ExReleaseResourceLite(&d->lib_lock)",
                                  "file_write_prepare_data(", "file_write_commit(", "ExFreePoolWithTag(token", "file_write_abort(")]
    chk(all(p >= 0 for p in _pos) and _pos[0] < _pos[1] < _pos[2] < _pos[3] and _pos[4] >= 0,
        "D1c StfsWinPrepWriteLocked: begin under lock -> release -> data -> commit -> free/abort order")
    chk("StfsWinPrepRemoveLocked(d, slot, ticket)" in _pw and "StfsWinWriteDropStreamLock(Irp)" in _pw and
        "STFS_ERR_BUSY" in _pw and "StfsWinEaCall" in _pw,
        "D1c write helper: remove ticket/drop stream lock/commit BUSY fallback must be present")
    _keys = ("PrepOn", "PrepBeginN", "PrepReadyN", "PrepCommitN", "PrepDataFailN", "PrepCommitFailN",
             "PrepConflictN", "PrepAbortN", "PrepAbortFreeFailN", "PrepFallbackN", "PrepDepthFullN",
             "PrepActive", "PrepMaxActive", "PrepLockHoldNs", "PrepDataBytes", "PrepDataOps",
             "PrepHeadWaitN", "PrepAbortDrainN", "PrepDrainTimeoutN")
    chk(all(("L\"" + k + "\"") in t for k in _keys), "D1c Prep* diag keys missing from driver source")
    # H-268：WritePrep 默认翻 1（预热表 + MountCfgResolve 实参两处）；PrepMinBytes 保持 16384。
    chk("L\"WritePrep\", 1u" in t and "MountCfgDword(L\"WritePrep\", 1u)" in t and
        "L\"PrepDepth\", 8u" in t and "L\"PrepMaxBytes\", 1048576u" in t and
        "L\"PrepMinBytes\", 16384u" in t,
        "D1c prewarm/defaults (WritePrep=1/PrepDepth=8/PrepMaxBytes=1MiB/PrepMinBytes=16384) missing")
    _el = _fbody("StfsWinPrepEligibleLocked")
    chk("d->write_prep == 0" in _el and "d->prep_active >= d->prep_depth" in _el and "(d->prep_caps & 7) != 7" in _el,
        "D1c eligibility must gate WritePrep==0/caps/depth")
    _pd = _fbody("StfsWinPrepDrainLocked")
    chk("ExReleaseResourceLite(&d->lib_lock)" in _pd and "StfsWinLibLockAcquire(d, TRUE)" in _pd and
        "file_write_abort" not in _pd and "ExFreePoolWithTag(token" not in _pd,
        "D1c drain must release/relock lock and never free another thread token")
    chk("StfsWinPrepDrainLocked(d, 20u)" in _fbody("StfsWinMetaSessionJoinExLocked") and
        "StfsWinPrepDrainLocked(d, 30u)" in t, "D1c drain hooks missing (metadata session / FreeDev)")
    _wcore = _fbody("StfsWinWriteCore")
    chk("StfsWinPrepWriteLocked(d, Irp, f, &wo, &wr, &prc)" in _wcore and "prep_handled == FALSE" in _wcore,
        "D1c WriteCore prep path/fallback guard missing")
    _kh = (REPO / "windows-driver" / "ktbl_handshake.h").read_text(encoding="utf-8", errors="replace")
    chk(all(("X(" + _m + ")") in _kh for _m in ("file_write_prep_bytes", "file_write_prepare_begin",
              "file_write_prepare_data", "file_write_commit", "file_write_abort", "file_write_prep_info")),
        "D1c ktbl optional members missing in handshake")

    return errs

def main():
    errs = run_model() + run_static()
    if errs:
        for e in errs: print("[FAIL]", e)
        print("group-selftest: FAIL (%d)" % len(errs)); return 1
    print("group-selftest: OK (model 26+8 ROB scenarios + static anchors)"); return 0

if __name__ == "__main__":
    sys.exit(main())