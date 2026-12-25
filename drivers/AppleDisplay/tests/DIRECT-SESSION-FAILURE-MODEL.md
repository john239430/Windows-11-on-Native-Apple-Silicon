# J813 DCP session (stage 2): failure model

Written before the RTKit compatibility flags and the J813 session core. The
session wakes the live DCP and runs, in Linux's order: RTKit WAKE (INIT,
HELLO, EPMAP, STARTEP of the system endpoints, IOP power, AP power), the 0x20
system endpoint (AFK rings, drained, no EPIC traffic sent), STARTEP 0x2d,
STARTEP 0x37, SET_SHMEM, InitComplete, then the H17G IOMFB client. Reference:
Linux e50ba38 via linux-j813-dcp-startup-spec.md sections 1-2.

## RTKit layer (shared runtime; J813 behaviour behind NTASI_RTKIT_COMPAT_*)

1. Answering a firmware-placed buffer. Linux's DCP rtkit_ops have no
   COPROC_PLACES_BUFFERS flag, so a buffer request carrying an IOVA gets no
   reply on J813. The existing runtime replies (m1n1/J414s behaviour). With the
   flag: record the IOVA and size, send nothing.
2. Rejecting a placed OSLog buffer. Today any OSLog request with an IOVA is
   ERR_BUFFER. With the flag it is recorded like the others.
3. Acking or failing on OSLog log messages. On t8142 Linux deliberately sends
   no ack for OSLog type 2 and ignores types 3..5; the runtime returns
   ERR_PROTOCOL, which would end the session. With the flag: ignore silently.
4. Failing on an unknown syslog/ioreport/crashlog type. Linux only warns.
   With the flag: count and continue. A second crashlog buffer request is
   still a crash.
5. Answering a repeated buffer request with a smaller buffer. Linux replies
   again only for identical geometry and otherwise sends nothing; replying
   with the old, smaller buffer lets the firmware overrun it. With the flag a
   larger repeat is refused without a reply.
6. STARTEP order. Linux starts the advertised system endpoints in ascending
   order (1, 2, 3, 4, 8, 0xa). With the flag the runtime does the same.
7. Layout. ntasi_rtkit_runtime is embedded (through AppleDisplay) in
   AGXW_ADAPTER, whose size and crash-decoder offsets are pinned. The flags
   live in existing padding; the full AppleAgxWddm build proves nothing moved.
8. Existing callers. With the flags zero every existing behaviour is
   unchanged; the existing RTKit tests must pass untouched.

## Session layer

9. CPU_CONTROL written or the CPU stopped: WAKE mode only; no abort path that
   stops the ASC (the J414s fail-stop helper must never be called). The replay
   fails on any CPU_CONTROL write.
10. Application endpoints started out of order or early: 0x20 first, then
    0x2d, then 0x37, and only after both power states are ON.
11. SET_SHMEM word wrong: (dva << 16) | 0x40, DVA from the arena, 1 MiB.
12. The remote allocator (0x2d) answered. Linux never answers it; the
    session drops its messages.
13. AFK rings: GETBUF answered with an arena DVA, INIT_TX/RX accepted, START
    sent once both rings exist; received entries are consumed (rptr advanced)
    so the firmware never blocks on a full ring.
14. A deadline missed: every wait is bounded (1 s per RTKit step and for the
    AFK start ack, as Linux), and the step that timed out is recorded.
15. Any failure after a buffer was handed to the firmware leaves that buffer
    allocated and mapped (never freed while the DCP may use it).

Found while writing the session (added before its code):

16. AFK ring stride. Linux derives the ring header stride from the INIT_TX/RX
    size, (size - bufsz) / 3 (afk_ring_stride, afk.h:120-133), because 26.x
    firmware uses 0x80 on some endpoints; the shared AFK runtime assumed 0x40
    and would refuse the rings. The runtime now takes the stride from the
    firmware (stored in existing padding, layout unchanged), places rptr,
    wptr and data at 1, 2 and 3 strides and rounds entries to it. A 0x40 ring
    behaves exactly as before. Transmit stays limited to 0x40 rings (refused
    otherwise); the J813 system endpoint never transmits.
17. GETBUF before INIT_ACK. Linux ignores RBEP_INIT_ACK and serves GETBUF in
    any state; the shared runtime requires the ack first. The session accepts
    a GETBUF that arrives without it and counts that it did.
18. Buffers the firmware asks for (D451, D452) mapped somewhere other than
    where the reply says, a D201 PIODMA map at a different DVA or onto other
    pages, a D452 DVA without the offset inside its first page, or a D454 /
    D202 that leaves a mapping behind.

## Cold restart after hibernation (F16)

Written before the cold-restart code (2026-12-16). After S4 resume Windows'
memory is back, but iBoot has cold-booted the machine: the DCP runs iBoot's
firmware again, and the DART roots (in iBoot's carveout, not OS RAM) hold
iBoot's fresh mappings. The arena slots that held our L2 tables are empty.
Our L2 tables, surfaces and firmware buffers are in OS RAM and came back
with the image. The session must rebuild the RTKit, AFK and IOMFB layers on
the fresh firmware while keeping the owner's scanout state. Ways it can
fail:

C1. A live DCP judged cold: hybrid sleep, an aborted hibernation or a plain
    D3 with the firmware still running. A second WAKE on a live IOP, new
    buffers mapped over old ones. Restart only when every owned arena slot
    in every stream is empty. If any owned slot still holds our entry, the
    session is live and nothing is sent.
C2. A cold DCP judged live: the driver keeps waiting on firmware that no
    longer knows it, and every swap times out. Any owned slot that is empty
    means the firmware is not ours.
C3. A mixed state: some owned slots empty, others ours or foreign, or
    iBoot's new boot placed its own table in an arena slot. Never overwrite
    a foreign root entry. Refuse with no root write and no mailbox word, and
    leave the session stopped.
C4. Old firmware buffers freed while still mapped, or never freed. The D451
    buffers, syslog/ioreport pages, the AFK ring and the 1 MiB shmem are
    unmapped through our tables first, after those tables are republished
    in the new roots, and only then released. A failed unmap keeps the
    pages (C14).
C5. A leak per resume: if the old buffers are never released, each cycle
    costs about 1.1 MiB of contiguous memory and arena space, and the Nth
    resume fails to map the shmem. After two cycles the session must hold
    the same allocations and tables as after one.
C6. The owner's surfaces lost: the Windows surface, the flip back buffer,
    external v3 surfaces and cursor pages live only in the SCANOUT stream's
    owned tables. After the restart, the new firmware must reach them
    through the new roots, or the first present DMA-faults.
C7. The SCANOUT republish refused: scanout_invalidate needs a pending range
    within one slot, and a slot not in live_slots. The restart sets the
    range of each republished window and clears live_slots (the new
    firmware scans nothing of ours).
C8. The DART fault baseline from the previous boot compared with the fresh
    DARTs, so the first flush stops the owner (ruling F). Reset the baseline
    before the republish and take it again after the restart.
C9. s2r_state left DOMAINS_OFF from an S2R before hibernation: panel D0
    would warm-restart fresh firmware. A cold restart leaves it RUNNING.
C10. Stale swap state: open_swap_id, owed, channel_dirty or the DCPEP async
    stack from the old firmware. The first present after resume would wait
    for a D590 that never comes. All of it is reset.
C11. Stale mailbox words from before hibernation, left in the IRQ ring and
    read as replies to the new WAKE (platform). The ring is emptied before
    the restart.
C12. The panel left black: the owner still believes the panel is on, and
    skips the restore present as redundant. After a cold restart the panel
    is treated as off. If it was on before, the owner presents its surface
    again at the saved level.
C13. An external v3 swap in flight across hibernation never completes, and
    the WDDM side waits forever. It completes as ABANDONED.
C14. A restart failing halfway: the session stays stopped and never
    reports RUNNING, every buffer it handed to the new firmware stays
    mapped, panel power calls fail with STATE instead of touching hardware,
    and D0 still completes.
C15. A restart called while the session is running or was never started:
    refused.
C16. The client's property buffer leaked on each restart.
C17. Cursor flags from the old firmware: cursor_hw_visible stays set, so
    the hide on the new firmware is skipped. Reset them.
C18. iBoot's framebuffer moved, so the owner's iBoot scanout names an IOVA
    no longer mapped, and a blank present faults. The owner takes the new
    probe's scanout.

C19. A D451 buffer the old firmware still held at hibernation: its DVA
    stays mapped in DCP and PIODMA leaves we own, and its pages leak. The
    restart unmaps it from both streams and returns the pages.
C20. A swap a late A406 left open, or a call still owed, at hibernation:
    the first present on the new firmware sends A408 for a swap it never
    started, or reads a reply that is not its own. Both are dropped.
C21. A root entry written but not invalidated before the DART walks it.
    The simulator caches each DCP and PIODMA root page at every
    whole-stream invalidate, and DMA through an entry that differs from the
    cached one is a violation.
C22. A cold boot judged to be our own S2R power-down. Child D3 comes before
    the image, so the image always says DOMAINS_OFF, and a DCP that iBoot
    started and that waits for work reads actual 0 with its power manager in
    charge. Taking "actual 0" for "off" skips the restart, and the display
    never comes back. The words must be read with the whole rule (P2).
C23. The external surface that was on screen stays current while the panel
    is off, and only a swap replaces it. Windows asks for its pages back
    before the panel comes on, waits, and gives up. With no surface asked for
    and the panel off, release_dark retires it without a swap, but only when
    its live_slots bit is clear (the restart cleared it): a blank on a
    firmware that still runs does not prove that the pipe is done with it.
    While the domains are off the current surface stays: the restart or a
    swap has to come first.
C24. Windows frees surfaces that are no longer on screen while the display
    domains are off, as it does after the start of a new session with the
    panel off. An unmap that waits for the panel keeps their memory, the new
    desktop then finds none for its own surfaces, and with no desktop nothing
    turns the panel on. The page tables are in RAM and can change; the TLB
    command can't be sent to a DART without power, so the arena slot is
    marked owed (dark_slots). The next power-up flushes it after the DARTs
    answer and before the firmware runs. If that fails, the resume fails, the
    slot stays owed and the next resume turns the domains off and on again
    before it retries. Until the flush nothing can be mapped, so no slot is
    used again with an old entry behind it. The cold restart flushes every
    window and clears the marks.

Fault injections (the code changed one fault at a time, then the
j813-session suite rerun):

| Fault | Result |
|---|---|
| skip republish | caught: the start fails |
| keep the old DART fault baseline | caught: the start fails |
| no new baseline after the restart | caught |
| s2r_state left as it was | caught |
| skip reclaim | caught: allocations leak |
| skip the D451 buffer release | caught: the restart fails (C19) |
| skip the RTKit transport release | caught: allocations leak |
| live_slots left set | caught: the start fails |
| open_swap_id and owed left as they were | caught: the reused swap shows in the counters (C20) |
| cursor flags left as they were | caught |
| resume state reported COLD for MIXED | caught |
| restart does not check the resume state | caught |
| owner keeps panel_on | caught |
| owner fixup runs on a stopped session | caught |
| external: no ABANDONED event | caught |
| external: last_id kept | caught: the first present is refused |
| external: target not retired | caught |
| no client memset | not caught, and harmless: the client init during the start clears it. The memset is kept for a start that fails before that point |
| republish skips its invalidate | not caught: the start maps SHMEM and invalidates before the firmware's first DMA, so C21 still passes. Kept, so the restart does not rely on that order |
| resume power: "actual is not 0" means on | caught (C22) |
| resume power: a parent that is off is ignored | caught |
| resume power: S2R answered from the words or from s2r_state alone | caught, both |
| dark release: no live_slots check | caught (C23) |
| dark release: with the panel on, or with the domains off | caught, both |
| dark release: surface not marked retired | caught |
| dark unmap: the TLB command is sent anyway | caught (C24) |
| dark unmap: no flush at the next power-up | caught (C24) |
| dark unmap: a slot is cleared although its flush failed | caught (C24) |
| dark unmap: refused, as before | caught (C24) |
| dark unmap: the cold restart leaves the marks | caught (C24) |
| republish skips its barriers | not observable on a single-threaded host. Checked by review |
| rebase or republish accept a foreign root entry | cannot happen here: restart_cold has already refused MIXED (C1-C3). Kept as defense in depth |

### Kernel side (AppleDisplayDirectOwnerSuspend / Resume)

Adapter D3 calls Suspend and adapter D0 calls
Resume, both at PASSIVE and before AppleDisplay's fast mutex. Nothing here
runs in the host suite: the hibernate/resume pass on hardware is the test
(DcpResume* values under the AppleAgxWddm Parameters key, plus the owner
record).

P1. The service thread services a cold DCP between thaw and adapter D0,
    so the old session reads the new firmware's first messages. While
    Suspended it does not call the session.
P2. The resume reads the DART or ASC while the display domains are off,
    which raises an SError. The three PS words decide first
    (asi_direct_session_resume_power, Linux's rule): a domain is on when its
    parent is not off and it either reads fully on, or manages itself with
    "fully on" as its target. Only then are the DARTs read. If all three
    read the way our own S2R power-down leaves them and the session says it
    did that, the resume is warm and s2r_resume handles it later. Anything
    else stops the run and nothing is touched. The words go to the
    DcpResumePs* values.
P3. iBoot builds the new roots at a different PA. Each moved root is
    mapped and checked against OS RAM like at the start. A moved root
    whose slots still look like ours is refused.
P4. Old mailbox traffic reaches the restarted session: ISR ring entries or
    a staged message. Before the restart the ISR is muted, ProducerBusy is
    drained, the ring is emptied and HasRxMsg is cleared. The ISR is
    re-armed before RTKit WAKE, as at the start.
P5. The S2R re-arm flag survives the restart and re-arms the ISR again at
    the next panel-on. It is cleared at the restart.
P6. The restart fails after it adopted the new roots. Both mappings are
    kept (ResumeRoots) and the run stops.
P7. A refused or failed resume stops the run through the normal stop path:
    it sends no flip-disable swap and reads no crashlog from a DCP that is
    not ours.
P8. The hypervisor's fb shadow comes back unpaused after S4 and writes
    over our scanout. The resume pauses it again if it was paused.
P9. An external ABANDONED event is never delivered. Delivery runs after
    the restart, outside the lock.
P10. The panel was on at hibernation with no child D3 first. The resume
    turns it on through SetPanelPower, which owns the external and cursor
    ordering.

## Tests

The RTKit flags are tested in AppleRtkitRuntimeCoreTests.c next to the
existing cases. The session is replayed end to end against a simulated DCP
in tests/AppleDisplayDirectSessionCoreTests.c: the simulated firmware decodes
every mailbox word with its own layouts from the Linux notes, reaches memory
only by walking the T8110 tables the driver wrote (TTBR, L1, L2, L3 and the
subpage window), uses scattered physical pages above bit 40, and starts from
iBoot's tables (boot framebuffer, firmware-placed crashlog and OSLog). Runs:
stride 0x40 with INIT_ACK; stride 0x80 without INIT_ACK; no AFK start ack
(start still completes, as in Linux); no INITIALIZED (bounded failure, every
buffer kept); a busy arena slot in each of the three streams (refused before
any mailbox word). Each full run writes a JSONL transcript of every mailbox
word and IOMFB call when J813_SESSION_REPLAY_DIR is set.

Injected faults, each caught by the replay (2026-11-09, 20 of 20): compat
flags off; placed buffers answered; OSLog not silent; historical STARTEP
order; M1N1 boot (CPU write); 0x37 started before 0x2d; 0x2d answered;
SET_SHMEM DVA off by a page; AFK ring not drained; INIT_ACK required; AFK
stride fixed at 0x40; AFK rptr at +0x40; AFK rptr advanced by 0x40; PIODMA at
another DVA; D452 page offset dropped; D454 leaves the DCP mapping; D202
ignored; arena check skipped; failed start frees the shared memory; an
application endpoint started before the power check.

Not covered offline: the real firmware's timing, which RTKit buffers it
places on J813 (Linux does not record it), the real ring stride, and the
DART TLB flush itself (the simulator counts FLUSH_SID per stream only).
