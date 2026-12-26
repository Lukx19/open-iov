# Mirror Walk Shortcuts for Windows Guests

**Status:** implemented in `kernel/gsp_phys_verbatim.c`
(`gsp_phys_verbatim_sync_vas_locked()`). This note states when the mirror
walk may leave a guest page table unread, how long a table can stay unread,
and how each shortcut is audited.

## 1. Why the walk needs shortcuts

vgsp mirrors each guest GPU address space (VAS) into a host VAS. Before a
Windows paging copy releases its fence, `gsp_phys_verbatim_sync_all_vas()`
walks every VAS that has lanes, about seven walks per release. Two large
VASes hold thousands of 2 MiB windows. A walk that reads and compares every
leaf table of them takes 1 to 3 ms. During the first VRAM test after boot the
semaphore thread then spends most of its time in these walks, and the guest's
fence wait can time out.

## 2. The shortcuts

| Shortcut | Skips | Taken when |
|---|---|---|
| Fast shapes 2 to 6 | The merge of a window | The PDE pair and its leaf tables (compared directly) equal what the last merge saw |
| Empty PDE | The merge of a PDE without a window | Every leaf table it names is all zero and its block is pinned |
| Incremental walk | The compare of a window or an empty PDE | See section 3 |
| PTE-smart PD0 snapshot (`gsp_phys_verb_pte_smart`) | A whole PD0 | No dirty mark since the last walk and the settle time passed |

The incremental walk and a reused PD0 snapshot leave tables unread; neither
counts as a walk that read every leaf. On a Windows guest in PTE-smart mode 1
(not GB10B) a walk that reused a PD0 snapshot with leaf tables keeps the VAS
due (section 3): the next walk is not settled, so it reuses no such snapshot
and goes through those PDEs one by one. A window there is compared unless the
incremental walk of section 3 finds its counts unchanged. The
incremental walk is not used on GB10B.

The release path has its own filter: it leaves out a VAS that is at the
generation of its last walk, has no lane in flight and no unread table. A
walk that left a table out, saw a table being written, reused a PD0 snapshot
with leaf tables or failed its commit publishes an older generation, so the
next release walks that VAS again. A walk that skipped windows publishes its
generation like a settled walk: its skips rest on a walk that read every leaf
less than 100 ms before, and the repeated releases of one paging operation
then leave the VAS out. Keeping such a VAS due as well doubled the walks of
the Windows first VRAM sweep and cancelled the gain (section 4).

## 3. Incremental walk

The software engine counts its stores into the vidmem shadow, one counter
per 64 KiB block. `gsp_phys_verbatim_fb_write_begin()` runs right before a
store and marks the block busy (the counter's low byte counts stores in
progress); `gsp_phys_verbatim_fb_write_end()` runs right after it, ends the
busy mark and moves the count. The walk reads the counters of a PDE's leaf
tables before it reads the tables. After an equal compare it saves them with
the window (the tag), but not while a block is busy. The counters live as
long as the vidmem shadow, so a store's begin and end always find the same
table; a guest reset gives the table a new id, which voids every saved tag.
After the compare the walk reads the counters again: if a block was busy at
the first read or a counter moved since, nothing is saved and the walk keeps
the VAS due, so the next release walks it again even with no lane in
flight. This holds for every leaf table in video memory the walk compares,
also on paths that never save a tag (a lone 64 KiB table, a pair with one
table in system memory). The counters exist before the vidmem shadow is
published to the other writers, so no store begins without them.
A later walk takes the window as unchanged, without reading its tables, when
all of these hold:

| Condition | Why |
|---|---|
| Windows guest, PTE-smart mode 1 (the default there), not GB10B | Scope of the measurements |
| Both leaf tables are in the vidmem shadow, in blocks pinned as page-table blocks, and each table lies in one counted block | Every software write to them is counted |
| Same PDE pair and the same counters as at the saved compare, no store in progress | No counted write reached the tables |
| The window is still installed and mapped | A cleared window is rebuilt by a merge |
| No range-less dirty mark since the start of the last complete walk: RM call, guest TLB invalidate, VAS update, block move, guest DMA unmap | These can change tables without a counted store |
| A walk that read every leaf started less than 100 ms ago, the walk is not forced (TLB invalidate, cleared `last_sync_ns`) | Bounds what no event announces |

A dirty mark moves the range-less generation before the general one, with a
write barrier between them, and the walk reads them in the other order, so a
walk that sees a new general generation also sees the range-less mark. The
walk reads the range-less generation again at each PDE: after a mark it
compares the rest of the VAS, as a walk that reads every leaf would. The
same check stops the reuse of PD0 snapshots for the rest of the walk. The
100 ms row is checked by the walk itself, after the release filter of
section 2 has let the VAS in.

A walk that cannot skip starts a new tag epoch, so a skip always rests on a
compare made by that walk or a later one. A walk that leaves a table unread
also starts a new epoch. A VAS stays due, and the release path does not take
it as unchanged, while a table was written during its last walk, a PD0
snapshot with leaf tables stood in for a read, or its commit failed. Besides
the older generation, such a walk sets a due flag that both release filters
and the pre-submit check honour, so a release that sampled the generation
before the walk does not take the VAS as current; the pre-submit debounce does
not skip a due VAS. A due VAS is never settled, so its next walk reuses no PD0
snapshot with leaf tables; the incremental rules above still apply to each of
its PDEs. A TLB invalidate that failed, asked for or done by the commit after
a new PDE, is repeated by the next walk; the pre-submit debounce does not skip
that walk either.

PDEs without a window whose tables mapped nothing are remembered per VAS
(`empty_memo_ht`, at most 4096 entries) under the same rules. An entry is
used only if the previous walk visited its PDE, so a counter that wrapped
while nothing looked at the PDE cannot match; when the walk generation itself
wraps, the epoch moves on. A full memo drops the entries of earlier epochs, at
most once per epoch.

**Limit.** A guest CPU store into a page table through a direct BAR1 mapping
is not counted. If no TLB invalidate or other range-less mark follows it, the
host mirror can miss it for up to 100 ms of guest activity, until the next
walk that reads every leaf. The bound holds once the VAS enters a walk: an
idle VAS at the generation of its last walk stays outside the release walk
(section 2), as before this shortcut.

## 4. Audit

The debug build has `incr_audit=1`: a window or empty PDE the incremental
walk would skip is compared anyway. Each one counts as a candidate; a
candidate whose tables turn out unchanged counts as unchanged. For a changed
one the counters are read once more after the compare: if they moved, or a
store is in progress, the change cannot be told from a store that raced the
compare, and the candidate counts as inconclusive (written meanwhile); the
next walk compares it. A candidate whose tables could not be read counts as
unread. The audit keeps later walks eligible as if the candidates had been
skipped (generation and full-walk time), but its compares can repair a
mapping, so later candidates can differ from a build without the audit. Any
other changed candidate is logged (`incr_audit: the incremental walk would have kept a stale
window`) with the first changed entry and the counters saved and read now.
Windows with just a 64 KiB table are not tagged (their compare is
256 bytes). Qualification of a change to these rules requires the Windows
set and `vk_game` with `incr_audit=1` and zero changed candidates.
