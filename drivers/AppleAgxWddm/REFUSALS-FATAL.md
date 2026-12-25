# Refusals where Windows treats failure as fatal

Step 1.4 of the agreed design (2026-11-21); the agreement it belongs to is core/agxw_agreement.h, section 6. Every place the kernel returns a failure from a DDI where Windows treats failure as fatal (paging operations, the submit path, flips, fence queries, reset), each with its mark. The item-by-item list below is the read-only audit of commit 69d866d (line numbers are at that commit; 9708e45 moved MAP_APERTURE_SEGMENT's lines by a few), copied whole. The audit's classes map onto the marks like this:

- class 1 means **"cannot happen, because ..."**: the audit gives the reason with each item;
- class 2 (BUG) means **open**, unless it is listed below as fixed;
- class 3 (unclear) means **open**, with what would settle it.

Cross-cutting fact: every non-success inside DxgkDdiBuildPagingBuffer becomes STATUS_GRAPHICS_ALLOCATION_BUSY (Paging.c, AgxwPagingFailClosed), and dxgmms2 accepts only SUCCESS and a genuine STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER (0xC01E0001). STATUS_DEVICE_BUSY (0x80000011) fails NT_SUCCESS, so every "busy" inside BuildPagingBuffer is a bugcheck, not a soft refusal.

## The three refusals known from reading, and boot 166

- **Boot 166, MAP_APERTURE_SEGMENT refused with 0xC0000184 after unmaps: bug, fixed in 6e9458b (map) and 4ef64ad (unmap).** 651cd1b only added diagnostics. Held by integration/j813-paging-model cases c1 (boot 166's shape) and c2 (3000 random legal steps).
- **Owner busy** (MAP detail 200, live-overlap 202, UNMAP 211; AgxwStandardBackingMutationReadyLocked): **fixed** (ruling 2): a bounded wait outside DeviceLock (11 s, the firmware's job timeout), then, on G17, the GPU off (part 4, the coordinator's decision: below) and the request completes through its normal path; on the other backends the adapter stops taking GPU work and the request completes; cases c3, c3b, c3c, c6, c6b. The history of this item follows. One sub-case is **bug, fixed in 9708e45**: an exact replay of a live map whose owner is busy (case c4). The general cases c3 and c6 still FAIL. The audit's item 2 is how a quarantined primary reaches it: a quarantined write set keeps its references for the boot, so the next unmap or map of that primary bugchecks.
- **A kernel CPU user of a map or unmap** (detail 217): **fatal by design (confirmed by the coordinator, part 3), and cannot happen unless a CPU user ignores the revoked mark or keeps its flag past its own exit.** Its two conditions:
  - (a) The class B bound is our own critical sections, not the GPU's 11 s: **one 10 ms poll** (`AGXW_PAGING_CPU_USER_POLLS` 1 × `AGXW_PAGING_OWNER_POLL_MS` 10, Paging.c). Where it comes from: every CPU user of an allocation's pages holds DeviceLock for its whole use. A CDD present runs inside AgxwExecuteCddPresentInternal's DeviceLock section (Memory.c, AgxwMemoryLock to AgxwMemoryUnlock), with AgxwStandardCddLocked or AgxwPrimaryCpuBeginLocked to AgxwPrimaryCpuEndLocked and every exit ending a started write; the display's fallback copy runs inside AgxwResyncDisplayFallbackBacking's; TRANSFER and the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL run inside BuildPagingBuffer's. None waits inside. So the request's own reacquisition of DeviceLock after one poll has waited out any of them; how long that takes is the longest such section, the largest CDD present or copy (one primary, at most 256 MiB, `AGXW_MAX_PRIMARY_WRITE_PAGES`) or the largest aperture VIRTUAL_TRANSFER (one allocation), and the request does not time it, the lock does. A CPU user still flagged after that poll ends the wait at once (the forced attempt refuses with detail 217 before anything changes), whatever the GPU's bound would still allow (c6e: 10 ms, not 11 s, with the GPU idle and busy; it waited 11 s before).
  - (b) Every CPU user the unmap can see leaves on the mark. Those are the writers of PrimaryCpuWriteActive, which AgxwStandardBackingCpuUserLocked reads: AgxwStandardCddLocked, and AgxwPrimaryCpuBeginLocked to AgxwPrimaryCpuEndLocked. A busy owner's map or unmap gives the allocation the revoked mark (BackingRevoked, kept on every allocation since part 3). On a revoked backing each starts nothing and leaves no flag; the mark met between rows, no further row is written and the flag is cleared (c11, c11b, in the second program of the paging model, cpu-users, which runs the real code of km/AppleAgxWddmMemory.c). The other CPU users set no flag the unmap reads, and each is one DeviceLock section: the display's fallback copy, a TRANSFER, the CDD span maps, and the aperture VIRTUAL_TRANSFER and VIRTUAL_FILL, which also look at the mark before every chunk (c10c). A CPU user still there makes the request fail as before (a system stop), with the refusal record naming the allocation, never a success (c6d).
  - The UPDATE's wait for the shadow-writer gate (detail 185) has its bound, **15 s**: three waits of 5 s (`AGXW_ALLOCATION_SHADOW_WAIT_100NS`, `AGXW_ALLOCATION_SHADOW_WAIT_MAX_ATTEMPTS`, Memory.c:51-55), taken outside DeviceLock. Its holder is GPU work (class A): a submission whose GPU work still writes the shadow a leaf's old binding names. Since boot 2 (M1; the independent review's M1) the gate's being free does not end the wait: on J813 nothing else takes the gate and 185 is raised for any submission reference, reads included, so after the gate the UPDATE is re-run after each 10 ms wait outside DeviceLock until 185 clears or 11 s (the firmware's job timeout) have elapsed since the first 185, and only then is the GPU taken off (cases b2_m1_writer_clears_after_gate, b2_m1_writer_holds_past_bound). **Since part 4, past the bound the UPDATE does not fail on G17: the GPU is taken off, and the update then goes through its normal path** (the coordinator's GPU-off decision, which replaced the per-entry cut-off proof, its waiver and the orphan epoch, all removed). The same sequence serves every class A case on the GPU side, the busy owner above included (AgxwPagingGpuOffLocked, Paging.c; AgxwG17SessionGpuOffLocked, AppleAgxWddmG17.c; agxw_g17_boot_gpu_off, core/agxw_agx3_boot.c). In order: (1) poison: no new GPU work is accepted (PagingPoisoned) and no new mailbox traffic is started; (2) the firmware stopped on both roles, confirmed by the retained stop's readback (CPU_CONTROL & 0x30 == 0 and CPU_STATUS & 0x23 == 0x22, 2.5 s; a session a TDR already faulted is read back, not stopped again); (3) GFX, then GPX, to OFF, each confirmed by reading PS_ACTUAL, bounded (5 ms each, the power-on bound); (4) the adapter dead until reboot (`G17GpuOff`). From then on nothing in the driver touches a register or mailbox in the powered-off domains: every such access sits behind the dead state (the core's register, mailbox and TLB accessors, the session's register windows, the paging path's flushes, the G17 TLB note), a completion for work in flight when the adapter died writes nothing back (every allocation, every process), and the old-binding writer check passes, because no GPU work can exist. A job that faults afterwards is acceptable. Other backends keep the refusal (185). Cases: g1-g5 (the real core against a stand-in register file that traps any access after the off), c12, c12b, c12e, c3, c6b, c11d-c11f.
  - **A request past a class A bound whose GPU off cannot be confirmed** (detail 198 since boot 2, 197 before it, `AGXW_PAGING_DETAIL_GPU_OFF_UNCONFIRMED`; journalled under rule C's detail 32, `AGXW_RULE_C_DETAIL_GPU_OFF_UNCONFIRMED`, with the step in the journal's where (flags field) and the last values read in its detail: step 2, both roles' CPU_CONTROL and CPU_STATUS, 16 bits each; step 3, the PS register's offset and its last word): **fatal by design**, "could not confirm the GPU off". Nothing is applied and the request fails: an update applied while the GPU may still walk the entries is the worst outcome on the list, and a read of an unpowered block is its own system stop; a stop is second. This is the only stop left on this path. It cannot happen while the firmware's CPUs obey RUN and PMGR obeys its power-state target: the stop is the readback the PnP stop already uses (the stop request is our own write), and the power-gate is the reverse of the power-up every boot already confirms through the same PS_ACTUAL field within the same bound. A session that never ran (no platform) cannot have GPU work for a class A holder to wait on. Cases g2, g3, c12c, c12d, c3c.
- **Display holding** (UNMAP detail 212): **fixed** (ruling 3, corrected after the security review of f94770b): the display is a class-A user, cut off by removing its translation. The unmap revokes the range for the display (AgxwReferenceDisplayPhysicalPagesLocked takes no new reference to it), asks the flip worker to move scan-out off it and remove it from the display's DART (AgxwDisplayServiceApertureRemoval: UnmapScanout and the release of every cached surface over it), whether or not the switch to a driver-owned buffer was acknowledged (the switch itself is not implemented yet, so an on-screen surface removed this way marks the display path lost), and completes only once the display holds nothing of the range. What remains of detail 212 is **fatal by design, and cannot happen while the flip worker serves the removal**: if our worker has not removed it within 1 s, the unmap fails as before, naming the holder. Cases c7 (no DART entry and no display read after the return), c7b, c7c (acknowledgement late), c7d (never), c7e (a copy in flight), c7f (the worker never runs: the failure is seen). After the security review of 864f9d0: a surface's pages are released only once UnmapScanout has succeeded; our scan-out interface has no other way to remove a DART entry, so a failed UnmapScanout leaves the pages held and the unmap failing closed, the surface named in DisplayRemovalFailureSurface: **fatal by design, and cannot happen while the DART removal (UnmapScanout) succeeds** (case c7g: nothing released, the failure seen, never a success). A surface a pending present still names is removed only on a later pass, after the present has drained (case c7h).
- **A quarantined surface's unmap**: **open**; this is the owner-busy path above (audit item 2).

## The bugs, most likely first for dwm's first frames or the off-screen test

1. The no-producer refusal with the lift off: every first GPU submit leaves DxgkDdiSubmitCommandVirtual as STATUS_INVALID_PARAMETER (Submit.c, the end of AgxwSubmitCommandVirtualInner). **Settled from Microsoft's documentation (read 2026-11-21): a per-device error, not a system stop.**
   - Source: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_submitcommandvirtual . It says that for STATUS_INVALID_PARAMETER "the OS will put the calling device in an error state".
   - The same page also says: later calls on that device fail; the submission's fence counts as completed once all earlier packets finish, and the driver should update its last completed fence to it; every other return value is a bugcheck.
   - The deciding sentence, as the fix commit quotes it. The OS counts the refused SubmissionFenceId completed after all earlier packets finish, and at that point "the driver notion of the last completed fence ID should be updated" to it (the page above).
   - The obligation is **fixed** (178-fence, 2026-11-21; integration/j813-paging-model/FAILURE-MODES-178-fence.md, the fence program's cases f1-f18, e1-e13 and g1). Before the fix nothing moved LastCompletedFence for a refused fence, so QueryCurrentFence stayed below it.
   - What is now true at every refusing exit of the DDI:
     - The DDI's exits are: the lift off, a marked process, a poisoned adapter, the stop gate, malformed arguments, the G17 checks in AgxwSubmitG17Locked and G17Render.c, the TDR drain gate, and a preempt-held record not queued.
     - Each one leaves through AgxwSubmitVirtualAnswer (Submit.c). It answers STATUS_INVALID_PARAMETER for anything but SUCCESS, so no other status can leave the DDI.
     - It records the fence with its predecessor: the newest fence that entered either submit DDI before it (AgxwCompletionNoteSubmitFence).
   - The fence counts as completed once LastCompletedFence reaches that predecessor: at once when nothing is in flight, otherwise in the synchronized routine that reports the earlier fence. It is monotonic and only inside DxgkCbSynchronizeExecution (AgxwCompletionApplyRefusedFencesSynchronized, Completion.c).
   - QueryCurrentFence never answers below it, even when the synchronized boundary is busy. A DMA_PREEMPTED carries it.
   - It is never reported as DMA_COMPLETED. The page says the OS counts it itself, and reporting a fence VidSch no longer expects is 0x119/1 (A8).
   - A submit that returns non-success leaves nothing that can complete later under its fence. On the J813 no exit leaves a job, a pending entry or a G17 fence record for it (the exit table in j813/work/one-tree/rules/178-fence/REPORT.md). As a backstop, AgxwCompletionSynchronizedNotify, which every fence terminal passes, silences a terminal for a refused fence (F25, case g1):
     - one still waiting is matched against its slot;
     - one that has already counted fails the not-newer test;
     - the producer gets "subsumed" and retires it, and it is counted (RefusedFenceLateSilenced).
   - Evidence for the end-of-boot read:
     - The adapter counters RefusedFenceSeen, RefusedFenceCompleted, RefusedFenceCovered, RefusedFenceRepeated, RefusedFenceOverflow, RefusedFenceLast and RefusedFenceLateSilenced.
     - The DDI journal (AgxwG17DdiJournal), reason FENCE_REFUSED: a SUBMIT entry per refusal, status AGXW_REFUSED_FENCE_JOURNAL_QUEUED, REPEATED or OVERFLOW, detail predecessor << 32 | fence. A NOTIFY entry per completion, status AGXW_REFUSED_FENCE_JOURNAL_COMPLETED, detail count << 32 | fence. A NOTIFY entry per silenced terminal, status AGXW_REFUSED_FENCE_JOURNAL_SILENCED, detail count << 32 | fence. The first 16 of each are written, then powers of two.
   - Accepted limit, for boot 178 only (coordinator, 2026-11-21): with all 32 slots waiting (32 devices refused while the GPU is busy), a further refused fence is counted as overflow. A newer terminal covers it; until then QueryCurrentFence may be behind it, and it is not silenced. Before boot 2 (GPU work on), either bound it or keep the slot in the device.
   - DxgkDdiSubmitCommand (the non-virtual entry, Completion.c) allows no error at all: Microsoft's page for it says any error is a bugcheck (0x119).
   - DxgkDdiBuildPagingBuffer's page lists SUCCESS, STATUS_GRAPHICS_ALLOCATION_BUSY and STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER. The driver measured a bugcheck on ALLOCATION_BUSY from its paging path (boot 105; Paging.c, AgxwPagingFailClosed's comment); the measured rule stands.
2. A quarantined primary makes its next unmap fatal. **Open.**
3. After the first GPU fault the session is lost for the boot while TDR reports success. **Open**; the agreement states it.
4. One SetRootPageTable refusal poisons the whole adapter. **Open.** Since ruling 7 the resolve path no longer does: a root with no twin gets an empty twin, or with the reserve exhausted the process's devices go into error (MEMORY-MODEL.md R2). Every other SetRootFail stage still poisons.
5. A full aperture ledger (MAP 206, UNMAP 216): **cannot happen** (item 4, the coordinator's decision of 2026-11-21). The ledger has one entry per aperture page (262,144, about 18 MiB, allocated at adapter start; a larger aperture fails the start, never a request), and its entries, live and dummy, are pairwise disjoint, non-empty intervals of aperture pages, so they never outnumber the pages; a split needs only the slots its after-state has. Kept dense in [0, count), every walk is bounded by the entries in use (the core's plan by count + 2); ApertureLedgerLongestWalk records the longest. Case c5_ledger_full was deleted with this reason; c5_ledger_cannot_fill shows twice the old 4,096 entries never refused.
6. MPO3 refuses FlipImmediate, which Check3 approved. **Open.**
7. Display holding (UNMAP 212). **Open.**
8. Non-J813 only: user flip packets with Flags.Value != 0, same-segment TRANSFER and unhandled FILL on the local segment. **Open.**

Also from the paging tests, not in the list above: an unmap that cuts a 16 KiB table page (UNMAP 213, case c8): **fixed** (ruling 5): the cut twin is detached as a contained one is and the unmap succeeds; 213 remains only for the page-table transaction already in use (class 1: every Begin is paired with Commit or Abort under DeviceLock). Operation codes the dispatcher does not handle answer the fatal status (case c9 NOTE lines; the audit's A1 says which ones Windows may send to this driver). **Open** where the audit says unclear.

## Paging operations (ruling 6, 2026-11-21)

For every DXGK_BUILDPAGINGBUFFER_OPERATION, on J813 (the G17 backend: DXGKDDI_WDDMv2_1 at DDI version 0x6003, GpuMmuSupported 1, IoMmuSupported 0, PageTableUpdateMode CPU_VIRTUAL, the aperture as the only segment, Caps.c:485). The harness answer of each is case c9's NOTE line. Every WDK statement below is settled against the driver kit on disk (part 3): `d3dkmddi.h` of WDK 10.0.26100.6584, the kit the kernel build uses (`build-macos.sh`: `$AURORA_ASAHI_WORKSPACE/build/deps/wdk-arm64-26100.6584/package/c/Include/10.0.26100.0/shared/d3dkmddi.h`), and `d3dukmdt.h` of the SDK beside it for DXGK_PTE and D3DGPU_PHYSICAL_ADDRESS. Line numbers are that file's. The operation codes and their version guards are DXGK_BUILDPAGINGBUFFER_OPERATION, 4593-4629: TRANSFER, FILL, DISCARD_CONTENT, READ_PHYSICAL, WRITE_PHYSICAL and SPECIAL_LOCK_TRANSFER are marked "WDDMv1 Only" (4595-4597, 4598-4599, 4602); MAP_APERTURE_SEGMENT and UNMAP_APERTURE_SEGMENT "Common WDDMv1 & WDDMv2" (4600-4601); VIRTUAL_TRANSFER 8 and VIRTUAL_FILL 9 "WDDMv2 Only" (4604-4605); INIT_CONTEXT_RESOURCE 10 common (4608); UPDATE_PAGE_TABLE 11 to NOTIFY_RESIDENCY 15 from WDDM 2.0 (4610-4616); SIGNAL_MONITORED_FENCE 16 from WDDM 2.2 (4617-4619); MAP_APERTURE_SEGMENT2 17 and NOTIFY_FENCE_RESIDENCY 18 from WDDM 2.9 (4620-4623); MAP_MMU 19, UNMAP_MMU 20, NOTIFY_RESIDENCY2 21 and NOTIFY_ALLOC 22 from WDDM 3.2 (4624-4629). This driver reports WDDM 2.1 with GpuMmu, so it is a WDDMv2 driver.

- TRANSFER: implemented (AgxwMemoryPagingTransferLocked, a CPU copy). The header marks it WDDMv1 only (4595), so it is not issued to this WDDMv2 driver; its refusals below are class 1 for that reason, unless a boot record shows operation 0 on J813.
- FILL: not handled. **Cannot be issued, because the header marks it WDDMv1 only** (4596) and this driver is WDDMv2; a WDDMv2 driver is sent VIRTUAL_FILL instead. This holds on the non-G17 adapter too, so the earlier "bug on the non-G17 adapter" (which reports a local memory segment, Caps.c:561-574) is withdrawn: the header contradicts it.
- DISCARD_CONTENT: implemented (nothing to do; success). The header marks it WDDMv1 only (4597).
- READ_PHYSICAL, WRITE_PHYSICAL: not handled. **Cannot be issued, because the header marks both WDDMv1 only** (4598-4599). The earlier "reserved for system use" was from memory and is withdrawn.
- MAP_APERTURE_SEGMENT, UNMAP_APERTURE_SEGMENT: implemented; never refused for a busy owner, the display's hold, a cut table page or a full ledger (rulings 2-5, item 4). What remains fatal is fatal by design (details 212 and 217 above).
- SPECIAL_LOCK_TRANSFER: not handled. **Cannot be issued, because the header marks it WDDMv1 only** (4602). Also, its trigger, DXGK_ALLOCATIONINFOFLAGS.UseAlternateVA (3766), is Reserved00 in the WDDMv2 flags (DXGK_ALLOCATIONINFOFLAGS_WDDM2_0, 3817), and no source line sets it.
- VIRTUAL_TRANSFER, VIRTUAL_FILL: implemented. A local-segment allocation takes Memory.c's path (the non-G17 adapter). An aperture allocation, J813's only kind, is a CPU copy or fill through the aperture pages its GPU addresses name (Paging.c, AgxwVirtualApertureOpLocked, part 3). Its refusals, each before any byte: a malformed request (sizes, offsets, an unknown direction, or DXGK_TRANSFERVIRTUALFLAGS.Reserved set, which is **reserved by the header at line 4735; Windows does not issue it**) and GPU addresses the paging process's tables do not map with the needed permission, both class 1 (VidMm maps the addresses it names in the same paging stream); a destination frame another chunk reads, class 1 (VidMm's moves do not overlap); the paging process without a published root, class 1 (VidMm builds its tables first). A range under revocation or the revoked mark is not a refusal: the operation leaves the pages alone, is counted, and succeeds (C34).
- INIT_CONTEXT_RESOURCE, UPDATE_CONTEXT_ALLOCATION: not handled. **Cannot be issued, because we never create a context allocation**: no source line calls DxgkCbCreateContextAllocation or DxgkCbUpdateContextAllocation. The header ties INIT_CONTEXT_RESOURCE's hAllocation to the driver handle of a context allocation that DxgkCbCreateContextAllocation created (DXGKARGCB_CREATECONTEXTALLOCATION.hDriverAllocation, 4050-4053). UPDATE_CONTEXT_ALLOCATION's arguments (a context allocation's GPU address and private data, 4771-4777) mirror DxgkCbUpdateContextAllocation's (8690-8695).
- UPDATE_PAGE_TABLE, FLUSH_TLB: implemented.
- NOTIFY_RESIDENCY (15): implemented (nothing to do; success).
- COPY_PAGE_TABLE_ENTRIES (14): **implemented (defensively; the documentation does not say when it is issued)**, part 4, by the coordinator's ruling: "implement it defensively as you propose: a copy of entries between our twins that goes through the one construction path and the resolver, never a raw copy, test first." What Microsoft's public documentation says:
  - https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ne-d3dkmddi-_dxgk_buildpagingbuffer_operation: "This operation is called to copy page table entries from one location to another. Available starting with WDDM 2.0." Nothing on when it is issued, or on update modes.
  - ns-d3dkmddi-_dxgk_buildpagingbuffer_copypagetableentries: only NumRanges and pRanges.
  - ns-d3dkmddi-_dxgk_buildpagingbuffer_copy_range: SrcPageTableAddress and DstPageTableAddress are D3DGPU_VIRTUAL_ADDRESS, "aligned to 64KB boundary".
  - ns-d3dkmddi-_dxgk_gpummucaps: "When DXGK_PAGETABLEUPDATE_GPU_VIRTUAL is set, all paging operation will occur in the virtual address space of the system context." It does not exclude COPY for CPU_VIRTUAL drivers.

  The implementation (AgxwCopyPageTableEntriesLocked, Paging.c): each range's page-table GPU addresses are walked through the paging process's own tables to the page-table page, whose twin is found by that canonical page. The entries are read once from the source twin and re-resolved by the one construction path's resolver (AgxwTwinEntriesResolveLocked), never copied raw; an entry the resolver will not give is written invalid, counted (`PagingCopyEntriesInvalidated`) and its process marked (detail 30). A range that names no twin of ours, or whose geometry is not known and equal on both sides (the twins' level and index unit, recorded by VidMm's UPDATEs of them; whole 16 KiB entries; inside both tables; one process), writes nothing and is counted (`PagingCopyRangesSkipped`) and journalled (detail 31). Windows gets success. Its one refusal is a malformed request (pRanges NULL with NumRanges set), class 1. Cases c13, c13b, c13c.

  COPY keeps every guard UPDATE keeps (the security review of 6560f99: "COPY must keep every guard UPDATE keeps; it is a second way to write leaves, and it must not be a weaker one"). At leaf level the destination's covered VA is taken from the current hierarchy at the moment of the write (its process's root walked top-down, the one directory entry naming the twin), never inferred from earlier requests (a further review: an inferred base "can be stale"); a twin no entry names, or that two name, is not written (counted and journalled, detail 31). UPDATE's own guard takes the VA from its arguments. In a guarded G17 process the entries inside the driver-private range are skipped by UPDATE's own helper (agxw_leaf_update_driver_span) and counted by UPDATE's own note (AgxwG17RenderNoteLeafSkip); an unplaceable span writes none. The destination range's direct-binding records are removed in the same write (COPY has no allocation to bind). The mutation the queue mapper reconciles is noted, and a directory-level COPY re-asserts the driver leaves below it (security fix 1c), both as UPDATE does. COPY does not go through UPDATE's function itself: that function takes VidMm's DXGK_PTE form naming an allocation's pages, with the allocation, its DriverProtection and VidMm's CPU page, none of which a COPY carries, and a twin entry cannot be turned back into that form (a shadowed leaf names our shadow page). The two paths share the helpers, and UPDATE's write carries a note that a guard added there is added to COPY. Cases c13d-c13h. COPY's entries are not in VidMm's page; when VidMm moves the table, every entry a COPY wrote is written invalid in the rebuilt twin and in VidMm's new page (part 6, MEMORY-MODEL.md; cases c13i-c13l).
- SIGNAL_MONITORED_FENCE, NOTIFY_FENCE_RESIDENCY, NOTIFY_RESIDENCY2, NOTIFY_ALLOC, MAP_APERTURE_SEGMENT2: not handled. **Cannot be issued, because we report DXGKDDI_WDDMv2_1**: the header defines each only for a later interface version. SIGNAL_MONITORED_FENCE 16: WDDM 2.2 (4617-4619). MAP_APERTURE_SEGMENT2 17, NOTIFY_FENCE_RESIDENCY 18: WDDM 2.9 (4620-4623). NOTIFY_RESIDENCY2 21, NOTIFY_ALLOC 22: WDDM 3.2 (4624-4629).
- MAP_MMU, UNMAP_MMU (19, 20): not handled. **Cannot be issued**: the header defines them only from WDDM 3.2 (4624-4629), later than our 2.1, and we report IoMmuSupported 0.

---

# AppleAgxWddm refusal audit (kernel DDIs)

Source: j813-one-tree, commit 69d866d (branch codex/j813-one-tree), drivers/AppleAgxWddm. Read-only audit, 2026-11-21. Every file:line below was opened at that commit; paths are relative to drivers/AppleAgxWddm.

Classes used: (1) cannot happen for a legal request, with the reason; (2) can happen for a legal request: BUG, with the triggering sequence; (3) unclear, with what would settle it.

Adapter facts that decide what Windows may send (km/AppleAgxWddmCaps.c): WDDM 2.1 (DXGKDDI_WDDMv2_1, line 133; DDI table version 0x6003, km/AppleAgxWddm.c:5457), GpuMmuSupported=1 and IoMmuSupported=0 (136-138), PageTableUpdateMode = CPU_VIRTUAL (385), PreemptionAware=0 with NONE granularities (330-338), SupportPerEngineTDR=FALSE (334), PagingNode = 3D (152), PagingBufferSegmentId 0 (496). On the G17 backend (AgxwUsesAgx3Backend, km/AppleAgxWddm.h:4595: J813 unified owner or G17 render mode) the segment set is the aperture alone (Caps.c:485, 541); otherwise there is also a CPU-visible local memory segment (Caps.c:561-574). The WDDM 2.2 block (HwQueue, HwContext, periodic frame notification) is compiled out at 0x6003 (km/AppleAgxWddm.c:5581-5601).

## Part A. Fatal-class DDIs

### A1. DxgkDdiBuildPagingBuffer (km/AppleAgxWddmPaging.c AgxwBuildPagingBuffer, 4884)

Established and confirmed. Every non-success of the operation switch reaches AgxwPagingFailClosed (5135-5136), which returns STATUS_GRAPHICS_ALLOCATION_BUSY (0xC01E0102) at 4880. The driver's own comment (4872-4879): "NOT legal on this path. dxgmms2 26100.9168 accepts only SUCCESS and a genuine INSUFFICIENT_DMA_BUFFER from BuildPagingBuffer; every other status, ALLOCATION_BUSY included, bugchecks 0x10E/0xB". HARDWARE-ITERATIONS.md:3942-3945 records the same measurement ("Any other failure reaches bugcheck 0x10E/0xB"). FailClosed also sets PagingPoisoned for INVALID_DEVICE_STATE, DEVICE_NOT_READY, DEVICE_REMOVED, IO_TIMEOUT, DATA_ERROR, INTERNAL_ERROR (4856-4863); that is moot because the return already bugchecks.

The one legal non-success: STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER at 4992, returned before the operation runs when a token is required and DmaSize < 8 bytes. That is the documented "submit what you have and call me again with a fresh buffer" answer and is safe because nothing was changed. Hex note, settled in part 3 against ntstatus.h of the SDK 10.0.26100.6584 beside the kit (shared/ntstatus.h): STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER is 0xC01E0001 (line 17214), STATUS_GRAPHICS_ALLOCATION_BUSY 0xC01E0102 (17424); 0xC01E0100, the value in the brief, is STATUS_GRAPHICS_NO_VIDEO_MEMORY.

Prologue (before the switch):
- 4897-4900: NULL adapter or args, INVALID_PARAMETER (0xC000000D), then fatal. Class 1: dxgkrnl always passes both.
- 4901-4904: IRQL above PASSIVE, INVALID_DEVICE_STATE (0xC0000184), then fatal and poisoned. Class 1: the WDK calls this DDI at PASSIVE (the driver's own note at 1950).
- 4939-4945: pDmaBuffer NULL for anything except a CPU_VIRTUAL UPDATE_PAGE_TABLE, INVALID_PARAMETER, then fatal. Class 3. Microsoft documents the NULL buffer only for paging-process table initialisation (the comment at 4932-4937). Whether VidMm also sends FLUSH_TLB, MAP or UNMAP with a NULL buffer during that initialisation is not settled. Every boot that reached the desktop says the common sequence does not, but the record cannot name a rare one. To settle it: a NULL-buffer failure latches PagingFailureOperation with status INVALID_PARAMETER and detail 0. Read that on any 0x10E boot.
- 4948-4952: AgxwPagingAdapterReady false (1963-1982: Stopping, not Started, not HardwarePrepared, or on G17 no Uat), DEVICE_NOT_READY (0xC00000A3), then fatal. Class 1 between StartDevice and StopDevice. Class 3 for a paging call that lands after Stopping is set in StopDevice/RemoveDevice, if VidMm can still be tearing down; a boot log that bugchecks only at shutdown would show it. **Part 5: fixed on G17** (C67, case c14): Windows calls StopDevice before it destroys its contexts and VMs, so this could not be excluded on boot 178's shutdown. On G17 a request after Stopping, or after the stop completed, now goes through its normal path while the retained paging structures exist (HardwarePrepared, the UAT); every G17 paging operation is CPU work on our twins and ledger. The legacy backend keeps the refusal (c14b).

Operations this driver can be sent, given its caps (WDDM 2.1, GpuMmu, CPU_VIRTUAL page tables, no context allocations, no UseAlternateVA; enum values as d3dkmddi.h 4593-4629 gives them, settled in part 3; "Paging operations" above has the line numbers):
- Handled: TRANSFER 0, DISCARD_CONTENT 2, MAP_APERTURE_SEGMENT 5, UNMAP_APERTURE_SEGMENT 6, VIRTUAL_TRANSFER 8, VIRTUAL_FILL 9, UPDATE_PAGE_TABLE 11, FLUSH_TLB 12, COPY_PAGE_TABLE_ENTRIES 14 (part 4), NOTIFY_RESIDENCY 15 (an earlier "14" was wrong: 14 is COPY_PAGE_TABLE_ENTRIES). DISCARD_CONTENT and NOTIFY_RESIDENCY return SUCCESS with no work (5110-5118). Class 1, and truthful.
- Unhandled, so default gives NOT_SUPPORTED (0xC00000BB) at 5122, then fatal:
  - FILL 1. Class 1 on both adapters: the header marks it WDDMv1 only (4596) and this driver is WDDMv2 (VIRTUAL_FILL is its fill). The earlier class 2 for the local-segment adapter is withdrawn.
  - READ_PHYSICAL 3 and WRITE_PHYSICAL 4. Class 1: the header marks both WDDMv1 only (4598-4599).
  - SPECIAL_LOCK_TRANSFER 7. Class 1: the header marks it WDDMv1 only (4602), and its UseAlternateVA trigger is a reserved bit in the WDDMv2 allocation flags (3817); no source line sets it.
  - INIT_CONTEXT_RESOURCE 10 and UPDATE_CONTEXT_ALLOCATION 13. Class 1: they name context allocations (the header, 4050-4053 and 8690-8695), which the driver never creates.
  - COPY_PAGE_TABLE_ENTRIES 14: handled since part 4 (defensively, "Paging operations" above).
  - SIGNAL_MONITORED_FENCE 16 (an earlier "15" was wrong). Class 1: the header defines it from WDDM 2.2 (4617-4619), and this adapter negotiates 2.1, as km/AppleAgxWddm.h:1880-1883 says. The 2.9 and 3.2 operations (17-22): class 1 for the same reason.

MAP_APERTURE_SEGMENT, AgxwMapApertureSegment (2177). Every refusal goes through AgxwApertureRefuse (2135), which sets PagingFailureDetail 200-206.
- 2191-2194, detail 200 MAP_BUSY, STATUS_DEVICE_BUSY (0x80000011): AgxwStandardBackingMutationReadyLocked refuses the allocation being mapped. A warning-severity status is negative as an NTSTATUS, so NT_SUCCESS fails, 5135 sends it to FailClosed, and it is fatal like any other. BUG (class 2) after a quarantine; see items (b) and (d). Otherwise class 1: a non-resident allocation has no driver references.
- 2195-2208, detail 201 MAP_ARGUMENT, INVALID_PARAMETER. The sub-conditions:
  - SegmentId other than the aperture. Class 1: MAP is only sent for aperture segments.
  - Flags.Value with any bit above bit 0. Class 1, settled from the kit's d3dkmddi.h (part 4): DXGK_MAPAPERTUREFLAGS (4662-4673) has CacheCoherent (bit 0) and then `Reserved : 31` (4669); there is no ReadOnly bit (an earlier note here recalled one wrongly). The bits above bit 0 are **reserved by the header at line 4669; Windows does not issue them.**
  - AperturePagePfns NULL. Class 1 after AddDevice.
  - Range outside the aperture (594-606). Class 1.
  - MDL too short, or a PFN at or above 2^48 (616-646). Class 1: no Apple Silicon RAM sits at 2^48 or above.
  - Device or allocation handle not the driver's (2029-2046). Class 1 provided VidMm maps before it calls DestroyAllocation, which is the order the ledger comments assume.
- 2209-2227, detail 202 MAP_LIVE_BUSY, DEVICE_BUSY: the owner of a live overlap is busy. Reached only after a live overlap, which is itself the class-3 case of 203 and 204; fatal whenever it is reached (item b).
- 2233-2251, detail 203 MAP_NOT_REPLAY, INVALID_DEVICE_STATE: the one live overlap is not an exact replay (same range, allocation, flags and PFN snapshot; `agxw_aperture_replay_differs`). The device is not part of it: for a shared allocation `MapApertureSegment.hDevice` is the device the memory manager determined to be the owner, and NULL for the primary, so the same mapping can come again under another device. Until 0.52.8.0 it was, which refused a legal request (class 2). An accepted replay takes the new owner. The rest is class 3. VidMm maps over a live range only after unmapping it. Since 4ef64ad every UNMAP turns its whole range into a dummy, so a stale live entry left by an earlier "silent" unmap can no longer arise. Remaining doubt: a re-map after D0 or reset that splits differently from the original map. To settle: watch detail 203 or 204 with operation 5.
- 2258-2263, detail 204 MAP_LIVE_OVERLAP, INVALID_DEVICE_STATE: a live overlap among other overlaps. Class 3, same reasoning as 203.
- **Part 8 (N2), for 202-204:** a dead allocation's live entry is no longer an overlap at all. The MAP first unmaps every live entry over its range whose stamp names no live allocation, by the UNMAP path, and is then planned anew (`AgxwP8MapDeadEntryUnmapped`). Such an entry is an allocation destroyed while still mapped, kept live by P1. Since the ruling on DestroyPending, so is the entry of an allocation Windows destroyed whose destroy we deferred (`AgxwP8MapDestroyPendingUnmapped`). What stays 203 and 204 is a live, not-destroyed allocation's entry that is not an exact replay.
- 2253-2257, detail 206 MAP_SLOTS, INSUFFICIENT_RESOURCES (0xC000009A): no free ledger slot. BUG (class 2). The ledger is fixed at 4096 entries (AppleAgxWddm.h:594; capacity set at Paging.c:431), and the aperture is 1 GiB, 262144 pages (core/agxw_contract.h:3474). Live mappings and dummy fragments share the 4096 slots. Adjacent dummies are never merged (core/agxw_paging.c:1134-1168 only splits and releases what a new range covers). Triggering sequence: more than 4096 resident aperture allocations (page tables are aperture allocations too), or long churn that leaves the range cut into more than 4096 pieces (many dwm restarts, as on boot 166). Not a first-frames risk; a long-uptime risk.
- 2266-2271, detail 205 MAP_LEDGER, INVALID_DEVICE_STATE: the plan returned ERR_ARGUMENT (two overlaps starting before the range, a zero-length entry; core/agxw_paging.c:979-1001), or new_slot is not below capacity. Class 1 unless the ledger is already corrupt.

UNMAP_APERTURE_SEGMENT, AgxwUnmapApertureSegment (2300). Details 210-216.
- 2317-2329, detail 210 UNMAP_ARGUMENT, INVALID_PARAMETER: wrong segment, range outside the aperture, negative or unaligned dummy page, or dummy page at or above 2^48. Class 1.
  - **Part 8 (the coordinator's ruling on P2):** the invalid device or allocation handle is no longer refused. An UNMAP is governed by its range. A handle that does not resolve (a destroyed allocation's freed memory), is NULL over an allocation's entries, or names another allocation than the range's live entries is counted (`PagingUnmapHandleMismatches`, registry `AgxwP8UnmapHandleMismatch`) and journalled (rule C detail 37), and the range is unmapped as for any UNMAP. Its owner checks ask only each entry's live allocation, matched by stamp.
  - Microsoft gives NULL only for a DMA buffer: "hAllocation is NULL when a DMA buffer is unmapped from the aperture segment because DMA buffers are not explicitly created by the driver" (DXGKARG_BUILDPAGINGBUFFER, UnmapApertureSegment). The page says nothing of an UNMAP after DestroyAllocation.
- 2339-2346: no overlap, or the dummies already cover the range with the same dummy page. Returns SUCCESS with no change (core/agxw_paging.c:1095-1120). Class 1, and correct.
- 2347-2351, detail 216 UNMAP_SLOTS, INSUFFICIENT_RESOURCES: an unmap that splits one entry needs a free slot for the tail (core/agxw_paging.c:1037-1050). BUG (class 2), same full-ledger sequence as 206. A full ledger therefore fails the very unmap that would make room.
- 2353-2358, detail 215 UNMAP_LEDGER, INVALID_DEVICE_STATE. Class 1 unless the ledger is corrupt.
- 2373-2377, detail 211 UNMAP_LIVE_BUSY, DEVICE_BUSY: AgxwStandardBackingMutationReadyLocked refuses a live entry the range takes over. BUG (class 2): after any loss quarantine the refusal is permanent for that primary, and the next eviction or destroy of it bugchecks (items b and d).
- 2378-2383, detail 212 UNMAP_DISPLAY, DEVICE_BUSY: a live entry still has DisplayReferenceCount != 0. BUG (class 2) on any adapter whose scanout cache holds aperture references for surfaces that are no longer on screen. Class 3 on J813, where standard primaries are scanned from snapshot slots (item c).
- 2385-2391, detail 213 UNMAP_SHADOW: AgxwPageTableShadowUnmapPreflightLocked (1446-1481) fails. It returns INVALID_DEVICE_STATE when the range cuts one 16 KiB page-table twin, or when PageTableTransactionInUse is already 1 (1014-1020). Class 3 for the cut: VidMm unmaps whole page-table allocations, so a cut needs VidMm to split one, and the record would show detail 213. Class 1 for the in-use flag: every Begin is paired with Commit or Abort under DeviceLock (1336-1416) and BuildPagingBuffer holds DeviceLock. **Since ruling 5 the cut is not refused**: a twin whose 16 KiB the range cuts is detached like a contained one (Paging.c AgxwPageTableShadowUnmapPreflightLocked, AgxwDetachPageTableShadowsForUnmapLocked; case c8). 213 is left only for the transaction's begin failing (its storage missing, or in use outside a DeviceLock section): class 1. Part 4's list named the cut as class 3 by mistake.

UPDATE_PAGE_TABLE, AgxwUpdatePageTable (3644), with the drop in AgxwUpdatePageTableDropLocked (4364). A refusal is turned into SUCCESS, with an invalidated leaf, a process mark and a later submit refusal, only when all of these hold (AgxwUpdateDroppableLocked, 4307-4358): G17 backend, PageTableLevel 0, a non-NULL guarded client hProcess, an aligned CPU address, a status in the input list (4321-4330) and a detail in the input list (4334-4357). It stays fatal whenever the drop cannot get a transaction or shadow (4399-4410; "keep the failure (D11)"), and every refusal on a non-G17 adapter stays fatal.

**Part 8 ((c), (d)): what the drop keeps takes the one exit on G17** (`AgxwUpdatePageTableNotEstablishedLocked`, called in the dispatcher after the drop). It applies to the system process, the directory levels, and the details the drop keeps.
- The request succeeds.
- The touched entries are written invalid in the twin and in VidMm's page where a twin can be prepared (`AgxwUpdatePageTableInvalidateLocked`, the drop's invalidation, one to one at a directory level).
- It is counted by class:
  - `PagingNotEstablished[0..11]`: INITIAL_PTE, SPAN, VA, LEAF, TABLE, SHADOW, CHILD_SHADOW, INITIAL_ENCODE, OWNER (191-196), PARTIAL, ALLOCATION, OTHER;
  - with `PagingNotEstablishedLastDetail`.
- It is latched as the first-failure record if none is, and journalled (rule C detail 35, the class in the where's count).
- A guarded process is marked.
- The paging process (hProcess NULL, or system-flagged) stops there, with no GPU off, when its entries were written invalid (the coordinator's ruling 1, `PagingSystemNotEstablished`). Where they could not be placed, the GPU goes off. COPY, the other reader of its leaves, takes the GPU off when a range finds no twin after such a hole (`PagingCopyHoleGpuOffs`).
- A process that is gone takes the adapter dead by the confirmed-off path, whose failure (198) is the one stop.
- At the end of boot these are the registry values `AgxwP8Upd*` (PART8-REPORT.md).

Kept (the code shows them impossible, or they are the stop): HEADER, PROCESS, FLAGS, 64K_LEVEL, the level-2 root preflight, 198 (the GPU off not confirmed), DEVICE_NOT_READY, and the shadow-writer retry. The kept refusals, as the audit read them, with part 8's status:
- 3702-3710, detail HEADER, INVALID_PARAMETER: NULL CPU address or entries, misaligned, not CPU_VIRTUAL, Reserved0 set, or pPageTableEntries64KB set. Class 1 for the CPU address and the mode: our caps report PageTableUpdateMode CPU_VIRTUAL, which selects DXGK_PAGETABLEUPDATEADDRESS.CpuVirtual (header 2055-2070, DXGK_GPUMMUCAPS.PageTableUpdateMode 2152). The other two, per the coordinator's part 4 rule for the header's reserved and undocumented fields (no semantics invented for them):
  - Reserved0: **reserved by the header at line 4701; Windows does not issue it.**
  - pPageTableEntries64KB: **undocumented by the header at line 4707 (no comment, beside the DualPteSupported cap at 2126, also undocumented); Windows does not issue it.**
- 3711-3715, detail PROCESS, INVALID_HANDLE: unknown hProcess. Class 1 provided UPDATEs never follow DestroyProcess for that process.
- 3721-3724, detail FLAGS, NOT_SUPPORTED: unknown flag bits. Kept for the system process and for levels 1-2. Class 1, settled from d3dkmddi.h: DXGK_UPDATEPAGETABLEFLAGS (2081-2095) is Repeat, InitialUpdate, NotifyEviction and Use64KBPages; the one later bit, NativeFence (an hAllocation that is a native GPU fence), exists only from WDDM 3.1, later than our 2.1. The bits past the four: **reserved by the header at line 2092 (`Reserved : 28`, the form below WDDM 3.1; 2090 above it); Windows does not issue them.**
- 3737-3742, detail 64K_LEVEL: Use64KBPages above level 0. Class 1 (64 KiB applies to leaves only).
- 3768-3794, detail PARTIAL_CLEAR: an unaligned repeated initial clear whose PTE is valid. Kept for the system process (hProcess NULL). Class 1: the comment at 3763-3767 matches the measured Windows 11 shape.
- 3804-3827, detail INITIAL_PTE: an allocationless single-entry initial leaf with unexpected PTE bits. Not in the drop list, so fatal even for clients. Class 3: it is admitted only for "the exact captured InitialUpdate shape" (3801); any other VidMm shape is fatal. Settle with detail INITIAL_PTE in the record. **Part 8 (U1), fixed:** the segment check was wrong. Segment 1 (the aperture) is our normal segment, so the table page named by aperture offset is normalized through `AgxwNormalizeDxgkPteLocked` (LEAF), as every other PTE is. Only a PTE the normalization cannot resolve is refused, and that refusal takes the one exit (case p8_initial_pte_segment_one).
- 3877-3881 SPAN and 3884-3900 VA. Droppable for G17 level-0 clients; fatal for the system process and directory levels. Class 3 for the system process: boot 89's SPAN 0x10E (comment 3831-3843) was fixed by the partial-leaf invalidation, but only for allocationless updates. **Part 8: the one exit** for the system process and the directory levels (`AgxwP8UpdSpan`, `AgxwP8UpdVa`; case p8_system_va_one_exit: since ruling 1, no GPU off for the system process).
- PARTIAL_LIVE (a G17 allocationless partial leaf over a live group): droppable for clients; kept, so fatal, for the system process. **Part 5 (C68, case c14c):** the system process's one reachable shape is the exact inverse of the paging process's one-entry table mapping (the construction shape admitted as the initial table leaf), at the paging process's teardown, which C67 now serves after StopDevice. That inverse (one invalid logical entry at a group's start, no InitialUpdate, the hardware entry naming a live twin) invalidates the entry and succeeds. **Part 8:** a partial invalidation over a live data leaf is no longer refused. It takes the one exit: the group is written invalid, with no GPU off since ruling 1 (`AgxwP8UpdPartial`; c14c's second half).
- 3946-3950, detail STAGING. Class 1: the span check at 3878 already bounds output_count to one 2048-entry table (core/agxw_paging.h:89).
- 3994-3996, 4079-4086: leaf and table preparation details. 161-179 and 183 are droppable at level 0; directory-level TABLE details (181+) are kept. Class 3 per detail. **Part 8: the one exit** at a directory level and for the system process (`AgxwP8UpdLeaf`, `AgxwP8UpdTable`; case p8_directory_refusal_one_exit, detail 186: the entry invalid in the twin and in VidMm's page, the process marked).
- 4000-4017, detail SHADOW: the table transaction or the shadow prepare failed. Class 3: no free twin record among 4096 (AppleAgxWddm.h:595) would be a capacity BUG of the same kind as 206. **Part 8: the one exit** (`AgxwP8UpdShadow`). With no twin to write, nothing is placed and the owner is marked or the adapter goes dead.
- 4027 and 4039-4043, detail CHILD_SHADOW; 4056, detail INITIAL_ENCODE; 191-196, the twin's ownership (192 was H2, closed by C1's system lookup). **Part 8: the one exit** (`AgxwP8UpdChildShadow`, `AgxwP8UpdInitialEncode`, `AgxwP8UpdOwner`).
- 4088-4099, no detail, INVALID_DEVICE_STATE: the level-2 root preflight (3332) refuses the root for hProcess. Kept, and poisons. Class 3: settle with detail 0 and level 2 in the record. NOT REACHABLE on boot 178's path (verdicts 2.5), so it stays a refusal in part 8.
- The UPDATE retry waits at PASSIVE for the shadow gate when detail 185 (SHADOW_WRITER_ACTIVE) is set, then (boot 2, M1) for the writer itself, re-running the UPDATE every 10 ms: it waits rather than refusing, and past its bound (the gate's 15 s, or 11 s from the first 185 with the gate free) on G17 the GPU is taken off and the UPDATE goes through its normal path, not failed (part 4, under detail 217 above; the GPU off not confirmed is the one stop left, detail 198).

FLUSH_TLB, AgxwFlushTlb (4524). On G17 it always succeeds (4538-4543). Elsewhere: 4535-4537 NULL, and 4569-4572 DEVICE_NOT_READY when tlbi_asid is NULL or the hardware is not prepared. Class 1: AdapterReady already requires a configured kernel root.

TRANSFER, AgxwMemoryPagingTransferLocked (km/AppleAgxWddmMemory.c:10152). Since part 3 every refusal below is **class 1 on J813**: the header marks TRANSFER WDDMv1 only (4595), so it is not issued to this WDDMv2 driver (see "Paging operations"). The classes given per line are the audit's, for a WDDMv1 caller:
- 10167-10169, NOT_SUPPORTED when the source and destination segment are the same. BUG (class 2) on local-segment adapters, where VidMm relocates within a memory segment to defragment it. Not reachable on J813 if VidMm never sends TRANSFER for an aperture-only set (class 3).
- 10173-10174 INVALID_HANDLE, and 10185-10191 / 10221 INVALID_ADDRESS. Class 1.
- 10177-10184: on J813, NOT_SUPPORTED for a non-standard primary or direct-scanout allocation, and DEVICE_BUSY for a busy or quarantined standard primary (it also tests PrimaryCpuWriteFailed and AgxwG17RenderCpuAccessReadyLocked, the GPU's global state). Both class 3 on J813, provided VidMm never sends TRANSFER for an aperture-only set. If it does, the busy case is class 2 after any quarantine (item d).
- 10200-10208, DEVICE_BUSY when SubmissionReferenceCount != 0 on an eviction transfer. Fatal. Class 2 after a quarantine (item d). Otherwise class 1, if references always drop before the fence is reported (item b).
- 10233 and 10318: shadow sync or copy failure; sets PrimaryCpuWriteFailed at 10317. Class 3.

VIRTUAL_TRANSFER (Paging.c:5062-5090, Memory.c:11324) and VIRTUAL_FILL (Paging.c:5091-5109, Memory.c:11578). **Implemented for aperture allocations since part 3** (AgxwVirtualApertureOpLocked, Paging.c: a CPU copy or fill through the aperture pages the paging process's tables give, cases c10-c10f). **Part 8 ((a), (b)): the op in two phases** (MEMORY-MODEL.md, R3; the table of outcomes in FAILURE-MODES-178-paging.md).
- Phase 1 plans every page:
  - established: the frame is mapped now, not under revocation, and all four parts are the op's own allocation's;
  - otherwise, its 4 KiB pieces are looked up through the allocation's own live ledger entries: live, not live, or cannot be written.
  It decides the outcome from the plan alone.
- Phase 2 executes it through windows reserved at adapter start.
- On G17 nothing is refused but arithmetic overflow, no destination and a range past the scratch, all before any byte. Not refused any more:
  - a range past the allocation's size, which is planned (the coordinator's point 1);
  - an address out of the 16 KiB phase, whose leaves are not used;
  - a transfer whose destination is another chunk's source, which is zero-and-mark;
  - a GPU address the tables do not give: our own revoke can remove a leaf VidMm still counts on (the independent review's H1);
  - no paging process or root;
  - an allocation the driver cannot resolve;
  - a frame another allocation maps;
  - a write that fails.

  Each is done through the allocation's own backing, writes nothing where nothing is the allocation's, or zeroes the live pieces and marks the content's owner; with nobody to mark, the adapter goes dead (journalled under rule C detail 34).
- The legacy backend keeps its refusals, every check made as on G17. A frame another allocation maps leaves the op there (success, no byte).
- At the end of boot: `AgxwP8Virt*`, and the census `AgxwP8OpVirtTransfer`, `AgxwP8OpVirtFill`, `AgxwP8OpOther`, `AgxwP8OpOtherLastCode` (PART8-REPORT.md).

The lines below are the audit's reading of the local-segment path (the non-G17 adapter), which is unchanged:
- Both return INVALID_HANDLE when the system context resolves to no process (5077-5082, 5097-5102).
- Both accept only allocations with native_local set and the local segment in their set (11371-11375 INVALID_ADDRESS; 11616-11619 INVALID_DEVICE_STATE).
- J813's G17 set has no local segment: before part 3 any virtual transfer or fill VidMm sent there was fatal. Settled by part 3: the aperture path above. Since part 8 the census counts them by their own operation (VaDiagOpVirtualTransferCount and VaDiagOpVirtualFillCount), no longer in AgxwVaOpOtherCount.
- Both also refuse with STATUS_DELETE_PENDING (0xC0000056) at 11376-11378 and 11620-11622 when DestroyPending is set. Class 3: DestroyPending is set by a deferred DestroyAllocation, and VidMm can fill or transfer only an allocation it still owns. The open question is whether the driver defers destruction past VidMm's view (DisplayReferenceCount; the comment at Display.c:2076-2085).
- Both return DEVICE_BUSY at 11379-11385 and 11623-11629 for submission, display or read references. Fatal. Same class as the TRANSFER busy case: these paths need a local segment, which J813 lacks.


### A2. DxgkDdiSubmitCommandVirtual (km/AppleAgxWddmSubmit.c) and DxgkDdiSubmitCommand (km/AppleAgxWddmCompletion.c:4222)

Established and confirmed: AgxwSubmitCommandVirtualInner (8192) returns STATUS_INVALID_PARAMETER (0xC000000D) for every failure at 9476. The driver's comments call INVALID_PARAMETER "the DDI's only contract-legal rejection" (9490-9491, 9584). The J813 gate comment says what the driver assumes Windows does with it: "dxgkrnl then puts the device in error and treats the SubmissionFenceId as completed after the earlier packets" (km/AppleAgxWddmJ813.c:271-274). For scheduler-owned packets the driver's own comments say any error is 0x119: "Any error status escaping an accepted scheduler packet is bugcheck 0x119/arg1=2" (8288-8289), and "Taken means success: any other status here would be 0x119/arg1=2" (8270-8271). Packet kinds, in the order Inner tests them:
- K1, CDD present (system GDI context with Flags.Present), AgxwSubmitCddPresentPacket (6577). Handled means Inner returns SUCCESS at 8268, with poison if the internal status failed (8261-8265).
- K2, user present or flip (any Present/RedirectedPresent/Flip/FlipWithNoWait bit, not Paging or ContextSwitch, not a CDD context), AgxwSubmitUserPresentPacket (6999). G17 backends only (7010-7012). Always SUCCESS; a fence that cannot be queued poisons (7027-7032, 8276-8280).
- K3, paging and context switch, AgxwSubmitSchedulerPacket (6398). Always SUCCESS at 8299.
- K4, everything else: a user render or compute packet from D3DKMTSubmitCommand. Every failure below is INVALID_PARAMETER, a device error for the submitting process (the driver's assumption, not verified against dxgkrnl).

Refusals that reach the DDI return, by packet kind:
- 9582-9583, NULL args. Class 1.
- 9587-9596, drain gate closed (TDR or stop in progress), any packet kind. Class 3 for K1-K3: a scheduler packet refused here gets the 0x119 the comments describe, unless dxgkrnl has already stopped scheduler submission when the gate closes. The comment (9585-9586) says the gate closes "before dxgkrnl stops every racing submit", so a racing paging packet can be refused. To settle: count gate refusals of packets with Paging set (C3 counts only present bits, 9589-9594).
- 9612-9630, preempt admission closed and the hold record cannot be allocated or queued: INVALID_PARAMETER, any packet kind. Class 1 under this caps set: PreemptionAware=0 (Caps.c:330), so dxgkrnl should never preempt. Class 3 if it does; the allocation can fail under memory pressure.
- 9515-9564 (dependency ordering, non-G17 only): allocation or enqueue failure, and an unknown evaluate result, give INVALID_PARAMETER for K4. Class 3 (pool exhaustion).
- 8301-8305, AgxwSubmitArgumentsValidate (975-1024), INVALID_PARAMETER, K4:
  - Flags.Value != 0 (985-987). K2 never reaches it on G17. On a non-G17 adapter K2 falls through to this check: every user flip packet is refused. BUG (class 2) on G14 FULL if DxgkDdiPresent ever accepts a flip there. Also any K4 packet with an incidental bit such as NullRendering (the K3 comment at 6420-6430 says dxgmms2 adds such bits). Class 3 for K4.
  - Node or engine not 0. Class 1.
  - DMA size or private-data sizes outside the template. Class 1 for a correct UMD; the agreement must state the sizes.
  - Private-data version: V6 required when G17PrimaryWriteContract is set (J813), and V6 refused elsewhere: NOT_SUPPORTED or REVISION_MISMATCH (1004-1017). A UMD-contract rule, class 1 for a correct UMD.
- 8364-8367, scratch or pool allocation failed, INSUFFICIENT_RESOURCES. Class 3 (memory pressure).
- 8396-8399, PagingPoisoned. 8400-8406, Completion or Mailbox poisoned. Both HARDWARE_ERROR. K4. Not legal-request failures in themselves, but poison is sticky: PagingPoisoned is cleared only in AgxwG17BackendStart (km/AppleAgxWddm.c:1501), AgxwStartDevice (1912) and the G14 AgxwRestartInPlaceGpuEpoch (4052), and the J813 TDR handler does not clear it (G17Render.c:2800-2807). So after one SetRootPageTable refusal (A7) every later K4 submit of every process is refused until reboot. BUG (class 2) as a consequence of A7.
- 8407-8413, Stopping, not started, firmware not booted, or no context backend: DEVICE_NOT_READY. K4. Class 1 between start and stop.
- AgxwSubmitG17Locked (884-973), all K4:
  - 901-908, context unresolvable. Class 1 for a live context.
  - 912-915, AgxwG17RenderBindsDroppedLocked: the process had a paging update dropped (A1, the drop path), so every later submit of that process is refused. Deliberate (FAILURE-MODES D4). It is class 2 for whichever droppable UPDATE shapes VidMm sends legally; that list is the A1 class-3 items.
  - 916-925, private data invalid. Class 1 for a correct UMD.
  - 926-932, VM not walkable, INVALID_DEVICE_STATE. Class 3.
  - 934-943, V6/contract mismatch, NOT_SUPPORTED. Class 1 (already checked at 1004-1017).
  - 954-967, DMA fetch failed. Class 1 for a correct UMD.
- AgxwG17RenderSubmitLocked (km/AppleAgxWddmG17Render.c:2040), all K4:
  - 2062-2065, item (f), AgxwUnifiedNoProducerRefuse (km/AppleAgxWddmJ813.c:285), NOT_SUPPORTED internally, INVALID_PARAMETER at the DDI. Taken for every submit on the J813 unified owner unless J813FirstDrawLift is set (299-319). With the lift off, an ordinary user GPU submit (dwm's first render, or a small D3D11 test) reaches it every time: the device is put in error on its first Submit. Not a crash, by the driver's assumption about dxgkrnl. It is the designed state ("no GPU producer"), so class 1 against the design and class 2 against "dwm renders on the GPU". The open crash question is dxgkrnl's answer to a device error from dwm's own device: a dwm restart loop, after which the ledger churn of A1 (206/216) and item (d) apply.
  - 2068-2073, session Lost, HARDWARE_ERROR. Lost is set at 1653 and never cleared: only a new session state, allocated zeroed at start (1310), starts at 0, and the J813 TDR handler does not touch it (2800-2817). After one GPU fault under the lift, every later submit of every process is refused for the boot. BUG (class 2) against recovery: the driver reports SUCCESS from ResetFromTimeout but never recovers.
  - 2082-2120, command header framing. 2122-2134, VM not published, stale or JobBroken. 2136-2142, ShadowLive. Class 1 for a correct UMD, except JobBroken, which is a deliberate per-VM tombstone after a service failure.
  - 2143-2149, queue full, DEVICE_BUSY: 64 adapter fences (core/agxw_vm.h:134) or 8 pending per VM (G17Render.c:49). Class 3: dxgkrnl's per-node submit depth is not bounded by anything this driver tells it. To settle: AGXW_G17_REASON_QUEUE_FULL in the G17 journal under a tight submit loop.
  - 2155-2161, fence not newer than the newest. Class 1: no resubmission without preemption.
  - 2162-2176, job open or rebind failed. 2177-2193, compute check refusal. 2194-2195, AgxwPrimaryWritesAcquireLocked failed. 2216-2230, publish failed. Class 3 per journal reason.

DxgkDdiSubmitCommand (legacy, Completion.c:4222) never returns failure. Two silent no-ops:
- 4245-4255: packets after stop or TDR admission close return SUCCESS with no fence. Class 3: dxgkrnl's reset discards them. That is safe only if admission closes no earlier than dxgkrnl's own reset.
- 4353-4366: fence FIFO full, SUCCESS with no fence plus poison. The fence never completes, so a TDR follows. Class 3: the FIFO is "sized to the scheduler submission ledger" (4358).

The K3 handler has the same silent shape: 6415-6416 (IRQL), 6432-6435 (context switch with a NULL context or bytes), 6510-6518 (poisoned or not ready: a context-switch packet gets no fence), and 6495-6497 / 6530-6532 (enqueue failure). Each returns SUCCESS from the DDI with no fence queued, so dxgkrnl waits for a fence that never comes and times out. Classification:
- 6510-6518 combined with sticky PagingPoisoned: BUG (class 2) on J813 if dxgkrnl sends context-switch packets there. Each one becomes a TDR, and J813 TDRs change nothing (A4), so the TDR limit (by default 5 in 60 s, as I recall) ends in 0x116/0x117.
- The rest: class 1.

### A3. DxgkDdiPatch, DxgkDdiPreemptCommand, DxgkDdiQueryCurrentFence (km/AppleAgxWddmCompletion.c)

- Patch (3948): never fails. It returns SUCCESS for paging packets, a NULL record, and a malformed CDD record, which it marks FAILED so that SubmitCommand retires it (3967-3987); the public CDD status mapper is at 3892-3898. Comment: "Patch itself must never expose an internal error across the scheduler boundary" (3969-3970). Class 1.
- PreemptCommand (3818): never fails ("Any error return is VIDEO_SCHEDULER_INTERNAL_ERROR", 3828). Silent no-op at 3866-3880: the notification cannot be queued, so the preemption is never reported. The driver's own words: "dxgkrnl waits the full TDR timeout for a DMA_PREEMPTED that cannot come" (3870-3871). Also 3836-3837, drain gate closed, SUCCESS with nothing reported. Class 1 under PreemptionAware=0, where dxgkrnl should not call it; class 3 if it does (PreemptCommandCount at 3838 settles it).
- QueryCurrentFence (4372): INVALID_PARAMETER at 4378-4381 for node or engine != 0. Class 1 (one node). Otherwise SUCCESS with LastCompletedFence.

### A4. DxgkDdiResetFromTimeout, DxgkDdiRestartFromTimeout, DxgkDdiResetEngine (km/AppleAgxWddm.c)

- ResetEngine (4940): STATUS_NOT_IMPLEMENTED (0xC0000002) always (4952). Class 1: SupportPerEngineTDR=FALSE (Caps.c:334), so dxgkrnl escalates to an adapter reset and never calls it.
- ResetFromTimeout (4973) and RestartFromTimeout (5129): on J813 (AgxwTdrUsesG17Handler, 4963-4970) both go to AgxwG17RenderTimeout (G17Render.c:2784), which always returns SUCCESS.
  - Without the lift it records and does nothing (2800-2807), which is truthful because nothing ran.
  - With the lift it only arms TimeoutPending; the next service faults the session, sets Lost for good (1653), and quarantines every outstanding write set (1635-1649). Item (d) then turns the next unmap of those primaries into a 0x10E.
  - Class 2 as "success that leaves work undone": Windows assumes the engine is reset and usable, but every later submit is refused (A2, 2068-2073).
- Non-G17 adapters: ResetFromTimeout bugchecks itself with KeBugCheckEx(VIDEO_TDR_FAILURE) when it cannot stop DMA (5045-5051; comment "Returning an error makes dxgkrnl bugcheck anyway"); Restart returns the helper status at 5244. Not J813.

### A5. Flips: DxgkDdiSetVidPnSourceAddress and the MPO variants (km/AppleAgxWddmDisplay.c)

All three entry points (km/AppleAgxWddm.c:3560-3588) end in AgxwSetVidPnSourceAddressInternal (Display.c:4965). How dxgkrnl answers a failed scheduler flip is not recorded in the repo. The audit called this class 3, believed 0x119, to be settled with one deliberate refusal on a test boot.

**For boot 178 the drops below are switched OFF** (the coordinator's ruling on the fresh reader's D2-D5, merge 5, c93284eb). Everything after this paragraph describes the code with `AGXW_FLIP_DROPS_ENABLED` 1 (km/AppleAgxWddmFlipSwitch.h). The header's default is 0, and the package build and the kernel check pass no define. With it off:
- every hook is its a254ea6f form: the five SetVidPnSourceAddress exits (NULL allocation, display not started, publication closed, poisoned, no free slot) return their old statuses with no drop;
- the vsync gate is the old expression;
- no drop is queued or reported, the ControlInterrupt counters stay 0, and AgxwFlipDropsV1 is never written.

That is the behaviour boots 164 and 165 ran through an armed dwm restart loop and an ordinary shutdown without a stop. No record shows a flip refusal ever stopping the J813: boot 166's stop was a paging MAP failed closed (operation 5, 0xC0000184). The drops come back on the boot 2 track, with D2-D5 fixed and the reader's r2, r3 and r4 green (rule FLIPS-B2, red today by design).

**178-flips (the coordinator's shape): a flip no longer fails for a state the driver made itself.** Such a flip returns STATUS_SUCCESS and is dropped: no slot, no reference, nothing published. It is counted under its case, and its completion still reaches dxgkrnl (Display.c, AgxwDisplayFlipDrop and the helpers named AgxwDisplayFlipDrop*). Line numbers below are the audit's (69d866d). What is now true:
- 4975-4976, 4978-4980, NULL. 4981-4983, wrong VidPnSourceId. Class 1, unchanged.
- 4984-4987, hAllocation NULL: **a drop, success**.
  - Microsoft's page for DXGKARG_SETVIDPNSOURCEADDRESS describes hAllocation as "If non-NULL, a handle that the display miniport driver assigned to the allocation". The duty to "reprogram graphics hardware according to the specific private properties of the allocation" sits on that case only.
  - With NULL there is nothing to reprogram. The panel keeps what it scans, and nothing is latched: a zero cookie stalls every flip, as the 0.1.776 capture at the completion drain shows.
  - The test now comes after the flag, flip-mode, private-data and QueueDpc tests, so a NULL call with a bad flag is still refused, for the flag.
  - Counted as NullAllocation.
- 4988-4990, flags outside 0x1E7 (mask at 73): only the stereo bits 3-4 are excluded. Class 1 (no stereo caps), unchanged.
- 4991-4993, FlipImmediate together with FlipOnNextVSync. Class 1, unchanged.
- 4994-4997, driver private data present. Class 1: this UMD sends none. Unchanged.
- 4998-5000, no QueueDpc callback. Class 1, unchanged.
- **Drops now, success.** Each is counted under its own case:
  - 5001-5003, display not started (after the stop): DisplayStopped.
  - 5004-5008, publication closed (the quiesce, or a child-D0 transition's brief close): PublicationClosed.
  - 5011-5018, DisplayFlipPoisoned: Poisoned. The last such drop keeps DisplayFlipPoisonReason and DisplayFlipLastStatus, which tell the setter apart (3915 sets no reason; its status is DEVICE_PROTOCOL_ERROR).
  - 5019-5024, no free flip slot: NoSlot.

  No class 2 or 3 is left here: after a poison every later flip succeeds and is completed.
- 5025-5031, AgxwReferenceDisplayAllocation refused, INVALID_PARAMETER, unchanged. Class 3: the allocation must still be valid (not DestroyPending) when dxgkrnl flips to it. Not a state of ours.
- **A drop's completion.**
  - Microsoft's page for DxgkDdiSetVidPnSourceAddress requires the driver to pass DXGK_INTERRUPT_CRTC_VSYNC "to report the effective scan address". An MPO3 flip completes by its PresentId in DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2.
  - The datum still owed is queued in order (8 entries; at most four can be owed under the caps): the PrimaryAddress under the completion drain's latch rule, the MPO3 PresentId, or for a plane-off the plane disabled. Its position is the generation of the newest flip accepted when it was dropped.
  - The vsync worker reports the oldest one per vblank, as its own notification, once nothing older can still complete after it (AgxwDisplayFlipDropPublishable): no slot or pending present at or below its position, no older MPO3 completion unreported. Under the poison it waits only for a worker pass in flight: AgxwQueueDisplayFlipWorker refuses to queue the worker while poisoned.
  - A newer accepted flip of either kind erases nothing. A newer MPO3 completion is pended behind an older owed one (AgxwDisplayPublishLatchedMpoState).
  - A dropped plane-off is reported disabled: the base type-7 payload with Enabled FALSE, or the MPO3 PresentId, and the active plane state published disabled. This is safe because, when Windows takes the primary's pages back, our own revocation cuts the display's reach (AgxwDisplayRevokeApertureRangeLocked, AgxwDisplayServiceApertureRemoval).
  - Under the poison the vsync runs only while a completion is owed and dxgkrnl has vsync enabled (AgxwDisplayVsyncCanNotify). It touches no device: the notification and its DPC only. Each completion goes out once.
  - The queue is cleared at the end of every stop and at RemoveDevice (and at the start's publication), so nothing is reported after our stop has returned. A drop while the display is stopped is not queued.
- **Evidence.**
  - The driver key's REG_BINARY AgxwFlipDropsV1 (struct agxw_flip_drop_record, AppleAgxWddm.h, 20 words) holds every case's count, the poisoned detail, the last reason, the queued / overflow / reported / unlistened / plane-off / cleared-at-stop counts, and DxgkDdiControlInterrupt's vsync enables refused while poisoned, with those refused while a completion was owed.
  - It is written at PASSIVE only: at the end of every stop (AgxwQuiesceDisplayFlip) and at RemoveDevice (AgxwFinalizeDisplayFlip), each flushed; after a drop at PASSIVE; and at the 1st, 2nd, 4th, ... reported completion.
  - SetAddressTrace keeps the case as SetAddressRejectReason with status SUCCESS. DisplaySetAddressRejectedCount counts failures only, so accepted + rejected + drops = calls.
- Held by integration/j813-paging-model's fifth program, flips: cases f1-f23, failure modes in FAILURE-MODES-178-flips.md, committed red at f4d2ef0a, 583455f0 and a0a78d35.
- Open, and not this item:
  - MPO3's FlipImmediate refusal (below; item 6).
  - DxgkDdiControlInterrupt's enable still answers DEVICE_NOT_READY while poisoned, kept for boot 178 (it ran on boots 164-166). An owed completion then has no vblank: a stuck present queue on an already frozen picture, not a stop. Counted (VsyncEnableRefusedPoisoned, VsyncEnableRefusedOwed). Microsoft's page for DxgkDdiControlInterrupt lists STATUS_SUCCESS and STATUS_NOT_IMPLEMENTED and says nothing of what dxgkrnl does with another failure.
- SetVidPnSourceAddressWithMultiPlaneOverlay3 (4514):
  - 4535 (PlaneCount != 1) and 4543 (post-composition): class 1, because Check3 (4470-4512) refuses both shapes.
  - 4546-4551 refuses plane->InputFlags.FlipImmediate and any input flag outside 0x1D, but Check3 never tests input flags and the caps advertise FlipImmediateMmIo (Caps.c:313). Class 3, likely 2: an independent-flip or tearing present (sync interval 0) can send an MPO3 FlipImmediate the check already approved. No counter records this refusal; MpoSetAddressCount (4534) counts entries only.
  - 4559-4566, no context data, or the allocation fails AgxwMpoAllocationIsScanoutCompatible. Class 1, because Check3 tests the same predicate (4501). It becomes class 3 if the allocation changes between check and flip.
  - The plane-off (AgxwDisplayQueueMpoPlaneDisable) **drops** in the same four states (success, counted, PlaneOff too). Its PresentId is completed the same way, and the plane is published disabled.
- SetVidPnSourceAddressWithMultiPlaneOverlay (base, 4922): 4939 and 4949 for PlaneCount != 1 or a NULL allocation. Class 1, because the base check (4847) refuses those shapes (4779-4791). Microsoft's MPO pages carry no "If non-NULL" sentence for a plane's allocation, so these stay refusals.
  - The base plane-off drops as MPO3's does, and is reported disabled at the next vsync after anything older: the type-7 payload with Enabled FALSE. **Closed.** The path: the J813's caps (SupportMultiPlaneOverlay TRUE) and its DDI table (the legacy DDI, the base MPO pair and MPO3, no gate) leave every entry reachable, and boots 164-166's records do not name the DDI called. So the items are closed on every path; no path is left open behind a cap.
- Silent no-op: the flip slot is latched later by the PASSIVE display worker. For a J813 standard primary, the worker's snapshot acquire (Memory.c:13288-13307) refuses a quarantined or busy primary (DEVICE_BUSY) and refuses when both snapshot slots are held. What then happens to the flip's VSync report decides whether dxgkrnl waits for a flip that never completes. Class 3: trace AgxwStandardSnapshotAcquireLocked's callers in the display worker.

### A6. DxgkDdiPresent ("present" class; failures return to the caller, e.g. dwm) (km/AppleAgxWddmRender.c:223, wrapped at km/AppleAgxWddm.c:3550)

- CDD blt and colour-fill branch (system GDI context): INVALID_PARAMETER for shape refusals (330, 346), and INSUFFICIENT_DMA_BUFFER at 374 and 439. INSUFFICIENT_DMA_BUFFER is the legal "bigger buffer" answer for DxgkDdiPresent and DxgkDdiRender (MultipassOffset is preserved at 374).
- Flip branch: INVALID_PARAMETER for a system or internal context, not a flip, flags outside 0x200C, or no source (453-476). STATUS_GRAPHICS_CANNOTCOLORCONVERT (0xC01E0008 as I recall the header) for the staged predicate (478-523): context state, adapter state (including PagingPoisoned at 489-491, sticky), context table, paging plan, not shareable, and on the J813 unified owner AGXW_FLIP_REJECT_NOT_LIFTED (515-518) unless the lift is on. A present-class refusal, so dwm falls back or fails that present. The CANNOTCOLORCONVERT choice is the documented "use another path" answer.
- Item (e), a user flip that passes DxgkDdiPresent and is then refused in the submit path:
  - On a G17 backend: cannot happen. A packet with any present or flip bit on a user context is taken by AgxwSubmitUserPresentPacket (Submit.c:6999-7046) and always returns SUCCESS. A failed fence queue poisons instead of refusing (7027-7032, 8276-8280).
  - On a non-G17 adapter: the same packet reaches AgxwSubmitArgumentsValidate and is refused for Flags.Value != 0 (985-987). BUG (class 2) there; not J813.
  - A J813 flip accepted under the lift can still be refused later, at SetVidPnSourceAddress (A5: poison, slot, reference, MPO3 FlipImmediate).
- Render (Render.c:80), DxgkDdiRender, legacy patch path: INSUFFICIENT_DMA_BUFFER at 111 and 146 (legal); INVALID_PARAMETER, INVALID_USER_BUFFER and NO_MEMORY otherwise (103, 114, 119, 130, 148). Caller class (the runtime's Render call fails).

### A7. DxgkDdiGetRootPageTableSize, DxgkDdiSetRootPageTable, DxgkDdiCreateProcess, DxgkDdiDestroyProcess (km/AppleAgxWddmProcess.c)

- GetRootPageTableSize (681): returns 0 (no NTSTATUS) at 690-694 for IRQL, PhysicalAdapterIndex != 0, or NumberOfPte above the root's entry count. Class 1: one adapter at PASSIVE, and NumberOfPte comes from the level descriptor (km/AppleAgxWddmProfile.c:106).
- SetRootPageTable (798) is VOID, so every refusal is a silent no-op with a sticky adapter-wide side effect. AgxwSetRootFail (789-795) calls AgxwPoisonPaging. PagingPoisoned then refuses every K4 submit (Submit.c:8396), every user flip (Render.c:489-491), and every context-switch fence (Submit.c:6510-6518, A2) until a start path clears it.
  - The refusals: NULL args or IRQL (834-845); NULL context (846-851); unresolvable context (890-900); entry count (913-920); root address (921-927); VM, process, process identity or backend lookup (929-968); desired root empty or geometry (983, 992); historical resolve miss (997-1005); resolved root invalid or mismatched (1013-1028); G17 AgxwG17RenderSetRootLocked failure (1037-1042).
  - Class 3 for the resolve and match paths. VidMm calls SetRootPageTable again whenever a root moves, and whether the "desired" root the driver derives always equals VidMm's new root after an eviction is exactly what the history resolver exists for. The rest are class 1.
  - BUG (class 2) in effect: one refusal for one process poisons every process, dwm included. The adapter-not-ready exits (828-833, 853-859, 892-895) only record and do not poison: class 1.
- CreateProcess (412): INVALID_PARAMETER for NumPasid != 1 (424-428); INVALID_DEVICE_STATE for IRQL (433); NOT_SUPPORTED for unknown flags (440); DEVICE_NOT_READY (444, 485); INSUFFICIENT_RESOURCES (452); the paging-twin status (474); OBJECT_NAME_COLLISION for a duplicate (499). Caller-class: the process's adapter open fails. Class 1, except the flags check, which is class 3: AGXW_PROCESS_SUPPORTED_FLAGS against what the OS sets for system and dwm processes. The trace step 3 settles it.
- DestroyProcess (608): INVALID_HANDLE (626-631); DEVICE_BUSY when devices or paging-DMA contexts still reference it (633-638) or a VM slot still names it (642-652); DRIVER_INTERNAL_ERROR when the list is corrupt (658-662). The comment says "WDDM destroys devices before their process object" (640-641), so the first two are class 1 provided device teardown always releases the VM slot. Class 3 for a G17 VM kept past device destroy (a retained write set or JobBroken). A refusal leaks the process object; dxgkrnl's reaction is unrecorded.

### A8. DxgkDdiCommitVidPn (km/AppleAgxWddm.c:3534)

INVALID_PARAMETER when the display is not started (3540-3542); otherwise AppleDisplayLibraryCommitVidPn's status. A mode-set failure is reported to the caller and is not a scheduler bugcheck. Class 1 for the guard; I did not audit the library.

### A9. Interrupt, DPC and completion paths that can drop a fence

- By design: AgxwG17rDropOutstanding (G17Render.c:1632-1649) drops every queued or running fence after a loss, except the faulted one, which is reported. That fault drives dxgkrnl's TDR, which retires the rest. Class 1, given the fault report reaches dxgkrnl.
- The silent SUCCESS-without-fence sites in A2 (Completion.c:4353-4366; Submit.c:6495-6497, 6510-6518, 6530-6532, 7024-7032) and A3 (Completion.c:3866-3880). Each turns into a TDR. On J813 a TDR changes nothing (A4), so a repeating cause runs into the TDR limit. That is class 2 only when the cause repeats; it repeats for sticky PagingPoisoned (A7).

### Known items, explicitly

- (a) Boot 166, MAP refused with operation 5 and 0xC0000184. The decision fix is 6e9458b ("a map may cross a placeholder's edge and span several (boot 166)"), with 4ef64ad for the unmap side. 651cd1b is "Diagnostics only: no decision changes" (its own message); it gave every refusal its detail. What can still fail a legal MAP or UNMAP:
  - A full ledger (206 and 216, BUG, long uptime).
  - Owner busy after a quarantine (200, 202 and 211, BUG; items b and d).
  - Display holding (212; item c).
  - The shadow preflight cut (213: fixed by ruling 5; what is left of 213 is class 1).
  - MAP flag bits above bit 0 (201: class 1 since part 4, reserved by the header at line 4669).
  - A non-replay live overlap (203 and 204, class 3).
- (b) AgxwStandardBackingMutationReadyLocked (km/AppleAgxWddmMemory.c:2104-2111). It returns STATUS_DEVICE_BUSY (0x80000011; fatal through 5135) for a J813 standard primary (AgxwStandardPrimary, 2092-2096: G17PrimaryWriteContract set and the plan is a standard primary) that has StandardGpuActive, PrimaryCpuWriteActive, SubmissionReferenceCount != 0 or ReadMappingReferenceCount != 0. Otherwise, including an unknown handle, it returns SUCCESS.
  - The normal completion path releases the references before the fence is marked (G17Render.c:2487-2491, then 2492). PrimaryCpuWriteActive is set and cleared inside one DeviceLock hold (Memory.c:13454-13530 are all *Locked). So the busy state is not visible to a paging call in the normal path: class 1.
  - Since 958b0b3 it no longer tests PrimaryCpuWriteFailed (comment 2098-2103).
- (c) Display holding: UNMAP detail 212 (Paging.c:2378-2383). Aperture-mapping DisplayReferenceCount is raised only by the non-snapshot scanout path (Memory.c:14700-14720, from Display.c:2484) and released only when a cached surface is evicted from the scanout cache. Eviction happens on reuse (Display.c:1985-2041), when a DestroyPending surface is reaped (2087-2149), or at stop (960-994).
  - So a direct-scanout surface stays referenced after it leaves the screen, while VidMm considers it unpinned. A legal eviction, or an unmap that runs before DestroyAllocation, then bugchecks. Class 2 on adapters where direct-scanout surfaces are cached.
  - On J813 the standard primary goes through the snapshot slots (Memory.c:14445-14447) and never raises a mapping reference. Class 3 there for any direct-scanout plan (AgxwG17PrimaryPlanValid, 2068-2074) that reaches the cache; settle with DisplayScanoutReferenceKind and detail 212.
- (d) A quarantined surface's unmap. AgxwPrimaryWritesQuarantineLocked (Memory.c:10575-10592) keeps a write set "for the boot" and never releases its submission references. Each page's reference was taken by AgxwReferenceAllocationShadowPhysicalForSubmissionLocked (10698-10699, which increments SubmissionReferenceCount at 7743), and only Cancel releases it (10606-10611). A published set also leaves StandardGpuActive TRUE (10806). The failed Complete path even re-sets it TRUE before returning (10833-10841).
  - So after any quarantine the primary's AgxwStandardBackingMutationReadyLocked is DEVICE_BUSY forever. Quarantines happen in AgxwG17rDropOutstanding (1640-1644) on every loss, TDR timeout (2605), service failure (2502, 2543), publish loss (2222, 2539), a level-1/2 rewrite under live work (2272), or a dropped level-0 update under live work (2355).
  - BUG (class 2). Sequence: under the lift, dwm renders to its standard primary; any GPU fault or TDR quarantines the set; dwm or the app recreates its swap chain, or VidMm evicts the primary; UNMAP detail 211 returns DEVICE_BUSY and bugchecks 0x10E. A TRANSFER of that primary would hit 10180-10183 the same way.
- (e) See A6: cannot happen on J813; BUG on non-G17 adapters.
- (f) See A2 (G17Render.c:2062-2065): with the lift off, every ordinary user GPU submit on the J813 unified owner ends in INVALID_PARAMETER (a device error) on its first Submit. By the driver's reading of the contract this is not a crash. It is the first thing dwm's GPU frames and any D3D11 test hit.

## Part B. Other DDIs (coarse: distinct refusal reasons per DDI)

"UMD" marks a reason that a correct user-mode driver can trigger, which the agreement must therefore state. Failures here return to the caller (runtime, UMD, dxgkrnl's object creation); none is a scheduler or VidMm bugcheck by itself.

DxgkDdiCreateDevice (km/AppleAgxWddmDevice.c:107). Every refusal is STATUS_NO_MEMORY (0xC0000017); the cause lives only in the trace step (AgxwTraceCreateDevice 1-8):
- NULL args (122); adapter not ready (126, 180).
- Flags beyond bits 0-1 (134). UMD-visible only through the runtime.
- Allocation (140); user UAT device init (160-164); process compatibility or reference (185-194).
- VM create failure, i.e. VM table full or backend refusal (206-232). UMD: too many devices per adapter.

DxgkDdiCreateContext (km/AppleAgxWddmContext.c:273). Mostly STATUS_GRAPHICS_DRIVER_MISMATCH (0xC01E0009):
- System-context shape (319-328) and the system-context count (343-352).
- Device not ready (302, 571 via AgxwContextDeviceReady 120-145). This includes sticky PagingPoisoned (141), so after A7 no process can create a new context.
- Internal or GDI context: a second GDI internal context from a different process is refused (412-426). Class 3 across a dwm or csrss restart, if the old one is not yet destroyed.
- User context with no private data, or on the system device (484). UMD.
- Platform not ready (490, 579). Node or engine affinity not 3D/1 (492-499). UMD.
- G17 shape checks (505-524). UMD.
- STATUS_NO_MEMORY (335, 404, 532).
- Context table full: a mapped status at 631-637.

DxgkDdiCreateAllocation (km/AppleAgxWddmMemory.c:16171, Impl 15518):
- INVALID_PARAMETER for NULL or adapter not ready (15540-15564), Flags beyond Resource (15566-15569), NumAllocations mismatch (15576-15578) and plan errors (15617-15618). UMD.
- GRAPHICS_DRIVER_MISMATCH for an unsupported plan (15614-15615). UMD.
- GRAPHICS_DRIVER_MISMATCH on J813 or G17 for any plan that is neither a G17 primary or standard primary nor restrictable to the aperture (15620-15630; the rule is core/agxw_memory.c:291-305: primary, scanout donor, adopt, or shareable plus VM-private). UMD.
- INVALID_PARAMETER for a standard-primary descriptor that is not A8R8G8B8 or X8R8G8B8 or has a bad pitch or size (15632-15644). UMD.
- NO_MEMORY (15656-15764).
- One automatic retry on INSUFFICIENT_RESOURCES after reaping deferred destroys (16214-16229).

DxgkDdiOpenAllocation (Memory.c:15135, Impl 15010):
- INVALID_PARAMETER for argument shape: count, flags beyond 0x3, SubresourceIndex != 0 (15023-15031); adapter not ready or handle-data callbacks missing (15034-15040); hAllocation 0 (15044-15045); handle data unresolvable (15061-15070); device or allocation invalid, or OpenCount saturated (15086-15096). UMD.
- GRAPHICS_DRIVER_MISMATCH: opening a VM-private allocation without Flags.Create (15076-15082). UMD.
- NO_MEMORY (15051-15052). A failed atomic scanout pair closes what it opened (15154-15185).

DxgkDdiDescribeAllocation (Memory.c:16337, Impl 16275): INVALID_PARAMETER for a NULL or unknown handle (16286-16289), a non-Describable allocation (16295-16297), or a refresh rate other than the panel's fallback (16309-16311). Class 3: a primary dxgkrnl describes before the driver marks it Describable.

DxgkDdiGetStandardAllocationDriverData (km/AppleAgxWddm.c:4662): returns AgxwGetStandardAllocationDriverDataImpl's status (4692). The Impl was not audited here; its status is traced at 4704-4725.

DxgkDdiValidateUpdateAllocationProperty (Memory.c:15396): INVALID_PARAMETER (15437) for an unknown allocation, a different supported segment set, a different preferred segment, SetAccessedPhysically, or any Reserved bit (15408-15431). UMD (D3DKMTUpdateAllocationProperty).

DxgkDdiEscape (km/AppleAgxWddm.c:4855, then km/AppleAgxWddmEscape.c:73):
- INVALID_PARAMETER for NULL (4861).
- NOT_SUPPORTED when not started or escapes are disabled by start policy (4863-4864).
- In AgxwEscape:
  - INVALID_PARAMETER for header, validation, device or flags, blob size, or an unknown op (81, 84, 113, 136, 160, 286); BUFFER_TOO_SMALL (88). UMD.
  - DEVICE_NOT_READY when G17 params, measured params or the backing pool are not ready (166, 176, 197). UMD: a UMD must tolerate it at startup.
  - DEVICE_HARDWARE_ERROR (219); DEVICE_CONFIGURATION_ERROR on a CNTFRQ mismatch (271); INTEGER_OVERFLOW (277).

DxgkDdiQueryAdapterInfo (km/AppleAgxWddm.c:4450, then km/AppleAgxWddmCaps.c:4355):
- INVALID_PARAMETER for NULL (4456, 4363); DEVICE_NOT_READY before start (4459-4460).
- NOT_SUPPORTED for any unlisted type (4430-4437; the listed types are 4368-4429).
- BUFFER_TOO_SMALL from the handlers (for example 104-105, 367-368, 501-507). DEVICE_CONFIGURATION_ERROR for the local segment when the backing pool is not ready (550-560, non-G17).
- UMD: the UMDRIVERPRIVATE size (4368).

DxgkDdiRender (km/AppleAgxWddmRender.c:80): see A6. INSUFFICIENT_DMA_BUFFER (111, 146) is legal; the INVALID_PARAMETER and INVALID_USER_BUFFER shape rules (103, 114, 130, 148) are UMD.

Destroy family. A refusal leaks the object; dxgkrnl's reaction is unrecorded:
- DestroyDevice (Device.c:245): INVALID_HANDLE (257); DEVICE_BUSY (270; 298, VM slot live references; 310, UAT device not destroyable); INVALID_DEVICE_STATE (291, 357, 369, 374).
- DestroyContext (Context.c:649): INVALID_HANDLE (661, 683, 707, 724); DEVICE_BUSY (669, dependency queue not idle; 738).
- DestroyAllocation (Memory.c:16694) and CloseAllocation (15340): INVALID_PARAMETER for a NumAllocations mismatch (16711, 15353).
- Class 3 chain: a G17 VM that keeps references because of a retained or quarantined write set gives DestroyDevice DEVICE_BUSY (298), which in turn gives DestroyProcess DEVICE_BUSY (A7).

Scheduling and clock DDIs (km/AppleAgxWddm.c):
- GetNodeMetadata: INVALID_PARAMETER (4883, 4893).
- QueryEngineStatus (4906), QueryDependentEngineGroup (4731), SetStablePowerState (4834): no refusal.
- CalibrateGpuClock: INVALID_PARAMETER (4763, 4792), DEVICE_CONFIGURATION_ERROR (4788), INTEGER_OVERFLOW (4790).
- FormatHistoryBuffer: INVALID_PARAMETER (4805, 4824), BUFFER_TOO_SMALL (4821).
- CollectDbgInfo: STATUS_NOT_IMPLEMENTED (4875), which only means no debug blob.
- ControlInterrupt: AgxwControlDisplayVsync's status (4850).

Display, VidPN and PnP DDIs (km/AppleAgxWddm.c):
- QueryChildRelations, QueryChildStatus, SetPointerPosition, SetPointerShape, IsSupportedVidPn, RecommendFunctionalVidPn, EnumVidPnCofuncModality, SetVidPnSourceVisibility, UpdateActiveVidPnPresentPath, RecommendMonitorModes, QueryVidPnHWCapability, SystemDisplayEnable: INVALID_PARAMETER when the display is not started (3344, 3361, 3388, 3400, 3411, 3423, 3436, 3498, 3597, 3610, 3622, 3637); otherwise the AppleDisplay library's status (not audited).
- QueryDeviceDescriptor: STATUS_MONITOR_NO_DESCRIPTOR (3375).
- QueryInterface: NOT_SUPPORTED (4438).
- SetPowerState: the display or transition status (4367-4393).
- ControlModeBehavior (Display.c:4620) and UpdateMonitorLinkInfo (4653): INVALID_PARAMETER for NULL or the wrong target (4627, 4660, 4665).
- PostMultiPlaneOverlayPresent (Display.c:4587): INVALID_PARAMETER for NULL or the wrong target or layer (4594, 4602).
- CheckMultiPlaneOverlaySupport and Check3: INVALID_PARAMETER only for NULL (4779, 4477). Every unsupported configuration is SUCCESS with Supported=FALSE, which is correct.

## Part C. Summary

Counts, over the Part A items above (one item per site or site group; an item with a split verdict is counted under its J813 class): class 1, about 48; class 2 (BUG), 15 sites making up the 8 distinct bugs below plus (f) against the rendering goal; class 3, about 42. The class-3 items fall into three kinds:
- Most hinge on an OS behaviour the repo does not record: which paging operations J813 receives, MAP flag bits, NULL DMA buffers, and dxgkrnl's answer to a failed flip.
- About a dozen can be settled from records the driver already persists: PagingFailureOperation/Detail, AgxwVaOpOtherLastCode, the SetRoot trace and the G17 journal reasons.
- The rest need one deliberate test.

A cross-cutting fact for the agreement: STATUS_DEVICE_BUSY (0x80000011) is a warning status, so NT_SUCCESS fails on it. Every "busy" answer inside BuildPagingBuffer (owner busy, display holding, transfer busy) is therefore a 0x10E bugcheck, not a soft refusal.

BUG items, most likely first for dwm's first GPU frames or a small off-screen D3D11 test on J813. Each gives the smallest safe change and its risk.

1. (f) No-producer refusal with the lift off (G17Render.c:2062-2065). Every first GPU submit ends in INVALID_PARAMETER, a device error. Not a crash by the driver's reading, but certain, and it drives dwm into device-recreate churn, which feeds items 3 and 5.
   - Change: none in the kernel. The agreement should say so, and the UMDs should read "no producer" from an escape or adapter-info bit and never submit (fall back to software).
   - Risk: low. Today's behaviour is unchanged for a UMD that ignores the bit.
2. A quarantined primary makes its next unmap fatal (item d). This applies under the lift after any GPU fault, timeout, publish loss, or level-1/2 or dropped-update loss with work in flight. Quarantined write sets keep SubmissionReferenceCount and StandardGpuActive (Memory.c:10575-10592, 10806, 10833-10841), so UNMAP detail 211, MAP detail 200, or a TRANSFER returns DEVICE_BUSY and bugchecks 0x10E when dwm or the test tears down its swap chain or VidMm evicts it.
   - Change: in AgxwStandardBackingMutationReadyLocked, do not count references owned by quarantined sets once the session is Lost and both GPU CPUs are stopped. Keep only QuarantinedWriteRefs, the content quarantine, which never refuses paging. Alternatively, release the submission references inside AgxwPrimaryWritesQuarantineLocked when the loss path has stopped the firmware.
   - Risk: medium. If any quarantine site fires while the firmware may still run (the level-1/2 and dropped-update sites say "work the firmware may still run through a hole", G17Render.c:2265), freeing the pages lets the GPU touch reused memory. Gate the discount on the stop, not on Lost alone.
3. The session is lost for the boot while TDR reports success (G17Render.c:1653, 2068-2073, 2784-2817). Under the lift, one fault leaves every later submit of every process refused: a device-removed loop for dwm and every test, and it is how item 2 gets reached.
   - Change: no kernel fix is small. A J813 restart path does not exist (a second firmware handoff hangs; km/AppleAgxWddm.c:4955-4962). The agreement should say "after the first GPU fault the adapter takes no GPU work until reboot", and the kernel should expose that as a queryable bit so UMDs stop submitting instead of looping.
   - Risk: low.
4. A SetRootPageTable refusal poisons the whole adapter (Process.c:789-795, through AgxwPoisonPaging). One process's root resolve or match miss (class 3 by itself) then refuses every user submit (Submit.c:8396), every user flip (Render.c:489-491), and every new context (Context.c:141). It also drops every context-switch fence (Submit.c:6510-6518), giving repeated no-op TDRs and possibly the TDR-limit bugcheck. Reachable at the first context creation of dwm or a test if VidMm's root and the driver's derived root disagree.
   - Change: replace AgxwPoisonPaging in AgxwSetRootFail with a per-VM or per-process mark (the AgxwG17RenderBindsDroppedLocked pattern), so only that process's submits are refused, and journal it. In AgxwSubmitSchedulerPacket, queue the context-switch fence even when poisoned: it carries no GPU work.
   - Risk: low. Each VM has its own TTBAT slot, so a bad root cannot reach another process's pages.
   - Now (2026-11-21 14:08 EST, branch codex/j813-178-setroot, eb114d4e, c0ca38e5 before the rebase onto 6a843137; the SetRoot half only, the fence half is not in it): the three stages boot 178 did not exclude no longer poison. An empty desired root (a SetRoot before the process's first level-2 publish) binds the process's empty root twin and succeeds. A NumEntries above ours (now checked once the process is known), the G17 backend's NOT_READY, and a first publication that finds its TTBAT slot taken (ERR_BUSY; the slot is never overwritten) mark the process: nothing is published, its later G17 submits are refused with STATUS_INVALID_DEVICE_STATE (AgxwG17RenderBindsDroppedLocked), the adapter is not poisoned. AgxwG17RenderSetRootLocked answers those two with their own statuses (AGXW_G17_SET_ROOT_NOT_READY = STATUS_DEVICE_NOT_READY, AGXW_G17_SET_ROOT_SLOT_TAKEN = STATUS_CONFLICTING_ADDRESSES). Each converted stage has its own count in the G17 render state, written by the journal's writer as driver-key DWORDs (AgxwSetRootDesiredEmptyBinds, AgxwSetRootEntryCountMarks, AgxwSetRootNotReadyMarks, AgxwSetRootPublishFailedMarks); each mark is also journalled as SET_ROOT PAGING_DROPPED at counts 1, 2, 4, ... (operation 63, detail 40/41/42) and counted in AgxwPagingDroppedUpdates. AgxwSetRootFail still poisons for: no argument, wrong IRQL, no context handle, an unresolvable context, the driver's own root geometry (entry count 0), an address outside the root segments, the VM not in the VM table, the VM's process missing or not matching, a recorded root with bad geometry, a resolved twin with an invalid address, and a G17 backend failure that is the session's (no G17 state, VM id out of range, the session lost or not usable, the handoff lock held, an invalid root). Since 6767f873 (2026-11-21 15:15 EST, the coordinator's ruling), a NumEntries below ours, 0 included, is honoured: the published twin's entries at or above it are written invalid before the publication (AgxwRootTwinInvalidateFromLocked), the process is not marked, and the shrink is counted (AgxwSetRootEntryCountHonoured, AgxwSetRootEntriesValidWhenForced, AgxwSetRootLastNumEntries, driver-key DWORDs beside the four). A nonzero AgxwSetRootEntriesValidWhenForced is a finding to read out on boot 178. For boot 2, beside M3: an entry forced invalid at SetRoot needs the same GPU translation-cache guarantee as an unmap. Proof: integration/j813-paging-model setroot program (FAILURE-MODES-178-setroot.md, cases s1-s8 and s5b-s5e). Not yet run on hardware.
5. A full aperture ledger: MAP 206 or UNMAP 216 returns INSUFFICIENT_RESOURCES and bugchecks 0x10E. The cause is more than 4096 live mappings plus never-merged dummy fragments (AppleAgxWddm.h:594; core/agxw_paging.c:1134-1168). Reached by long uptime and dwm restart churn (the boot 166 pattern), and faster by item 1's churn.
   - Change: coalesce adjacent dummy entries that carry the same dummy page in agxw_aperture_map_apply. Or grow the ledger at PASSIVE when slots run out; BuildPagingBuffer is PASSIVE and the transaction is preflighted. A full ledger must also never block an UNMAP: an unmap only frees slots, except for a split.
   - Risk: low. Host-testable in core; exact replay and the history resolver read only live entries (core/agxw_paging.c:1170-1181).
6. MPO3 refuses FlipImmediate that Check3 approved (Display.c:4546-4551; caps FlipImmediateMmIo, Caps.c:313). Class 3, likely 2. It needs a tearing or independent-flip present, so it is unlikely in dwm's first frames.
   - Change: accept FlipImmediate and pass it to the legacy path, which already accepts it (mask at 73).
   - Risk: low. The base path is unchanged.
7. Display holding (UNMAP 212): a cached direct-scanout surface keeps its aperture reference after it leaves the screen (Display.c:1985-2149; Memory.c:14700-14720). A legal eviction or destroy-unmap is then fatal. Mostly the non-G17 FULL adapter; class 3 on J813.
   - Change: on UNMAP of a surface that is cached but not current, evict it from the scanout cache synchronously at PASSIVE (QuerySurfaceRetired, then UnmapScanout), waiting a bounded time for retirement, before deciding. Never return DEVICE_BUSY.
   - Risk: medium. Waiting inside BuildPagingBuffer holds DeviceLock, so wait outside it, the way the shadow-writer retry at Paging.c:5011-5036 does.
8. Non-J813 only:
   - User flip packets are refused for Flags.Value != 0 (Submit.c:985-987; item e on G14). Change: extend AgxwSubmitUserPresentPacket beyond G17. Risk: low.
   - Same-segment TRANSFER (Memory.c:10167-10169) and unhandled FILL (Paging.c:5119-5123) on the local segment bugcheck 0x10E. Change: implement both as CPU copy and fill under DeviceLock, as TRANSFER already is, or stop publishing the local segment. Risk: medium (the CPU cost of a large defragment).

Not bugs, but the agreement must state them:
- INSUFFICIENT_DMA_BUFFER is the only legal soft answer from BuildPagingBuffer, Render and Present.
- INVALID_PARAMETER from SubmitCommandVirtual is assumed, not verified, to be a per-device error. Settle it once with a deliberate refusal on a test boot, for a user packet and for a scheduler packet.
- Every UMD-visible rule in Part B (private-data version V6 on J813, allocation plan shapes, escape sizes) is part of the contract.
