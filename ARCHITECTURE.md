# Kickmsg Architecture

## Shared-memory Layout

Every Kickmsg channel is a single POSIX shared-memory region containing
three contiguous areas:

```
Shared Memory Region (/dev/shm/prefix_topic)
┌─────────────────────────────────────────────────────────────────┐
│  Header              │  Subscriber Rings (N)  │  Slot Pool      │
│  (offsets, config,   │  (one MPSC ring per    │  (shared data   │
│   Treiber stack top) │   subscriber)          │   slots)        │
└─────────────────────────────────────────────────────────────────┘
```

The header stores offsets to the rings and pool sections, making the
layout self-describing and forward-compatible.


## Concurrency Model

At the channel level, Kickmsg is **MPMC** (N publishers, M subscribers).
Internally this is decomposed into **M independent MPSC rings**: each
subscriber owns exactly one ring, and all publishers write to all active
rings. No ring ever has two readers.

```
                      Treiber Free Stack
                      (lock-free, ABA-safe)
                      ┌───────────────────────┐
                 ┌───►│ free_top [gen:17 | 3] │◄────────────────────────┐
                 │    └─────────┬─────────────┘                         │
           1.pop │              │ [3]→[8]→[14]→NIL                      │
                 │              │ (linked via next_free)                │ 5.push
                 │              │                                       │ (rc→0)
            ┌────┴────┐         │   Slot Pool                           │
            │ Pub A   │         │   ┌─────────────────┐                 │
            │         │         │   │ Slot[0]  rc:2   │ ◄── published   │
            │ 2.write │         │   │ Slot[1]  rc:0   │ ◄── free ───────┤
            │ payload │         │   │ Slot[2]  rc:1   │ ◄── published   │
            │  into   │         │   │ Slot[3]  rc:0   │ ◄── free        │
            │  slot   │         │   │ ...             │                 │
            │         │         │   │ Slot[15] rc:0   │ ◄── free ───────┘
            │ 3.set   │         │   └─────────────────┘
            │ refcount│         │
            │   = N   │         │
            └────┬────┘         │
                 │              │
  4.push slot    │        ┌─────┴─────┐
  index to each  │        │           │
  active ring    │        ▼           ▼
                 ├──►┌─Ring[0]──────┐ ┌─Ring[1]──────┐ ┌─Ring[2]──────┐
                 │   │ write_pos: 42│ │ write_pos: 42│ │ (state=Free) │
                 │   │ MPSC via CAS │ │ MPSC via CAS │ │  unused      │
                 │   └──────┬───────┘ └──────┬───────┘ └──────────────┘
                 │          │                │
                 └──►...    │                │
                            │                │
           read + rc--      │                │  read + rc--
          (or evict+rc--)   │                │ (or evict+rc--)
                            ▼                ▼
                       Subscriber X     Subscriber Y
                       (read_pos=41)    (read_pos=39)
                        process-local    process-local
```

**Full cycle**: a publisher (1) pops a free slot from the Treiber stack,
(2) writes its payload, (3) pre-sets the refcount to `max_subs` (the
maximum number of subscriber rings), then (4) pushes the slot index into
each Live ring via CAS, releasing the reference inline for non-Live rings.
On the other end, each subscriber reads entries from its own ring and
decrements the slot's refcount. When the ring wraps, the publisher evicts
the oldest entry and decrements its slot's refcount too. In both cases,
whoever drives the refcount to 0 (5) pushes the slot back to the free
stack, completing the cycle.

The rings are independent: each subscriber consumes at its own pace.
A slow subscriber only overflows **its own ring** -- fast subscribers
are unaffected and keep receiving everything without loss.

```
Example: mixed-speed subscribers, all seeing the same write_pos

Ring[0] → fast sub     write_pos=1000, read_pos=998   (2 pending, plenty of room)
Ring[1] → slow sub     write_pos=1000, read_pos=936   (64 pending, ring full!)
Ring[2] → medium sub   write_pos=1000, read_pos=980   (20 pending, fine)
```

This is the entire point of per-subscriber rings vs. a single shared
MPMC ring: **no cross-subscriber impact**.


## Payload Contract

Kickmsg slots carry raw bytes -- there is no serialization or
deserialization step on the hot path. The publisher `memcpy`s (or
directly writes via `allocate()`) into a shared-memory slot, and the
subscriber reads the bytes as-is. This eliminates encoding overhead
entirely, but it requires that **payloads are self-contained**:

- **No pointers or references.** A pointer is only valid in the
  address space of the process that created it. Shared memory is mapped
  at different virtual addresses in each process, so any pointer stored
  in a slot will be meaningless (or dangerous) to the reader.
- **No heap-owning types.** `std::string`, `std::vector`, smart
  pointers, etc. contain internal pointers to heap allocations. They
  must not be placed directly in a slot.
- **POD structs are fine.** Fixed-size structs of scalars, enums, and
  arrays (e.g. `struct Imu { float ax, ay, az; uint64_t timestamp; }`)
  work out of the box.
- **Variable-length data** is supported by writing the raw bytes and
  passing the length via `send(ptr, len)`. The receiver gets the length
  from `SampleRef::len()` or `SampleView::len()`.

If you need to send complex or dynamically-sized types, serialize them
into the slot yourself (e.g. FlatBuffers, Protocol Buffers, or a
custom wire format). Kickmsg handles the transport; serialization is
the user's responsibility.


## Shared-memory Header

The region header is self-describing and forward-compatible.

`version` is 10. It adds the schema blob area: `Header` gained
`schema_blob_offset` and `schema_blob_capacity`, `config_hash` chains
`schema_capacity`, and `SchemaInfo` carved `blob_hash`, `blob_size` and
`blob_algo` out of its reserved bytes (see Payload Schema Descriptor). A
version-9 peer would place the rings at the wrong offset.

Version 9 left `Header` and `SubRingHeader` unchanged from 8; that
bump covered the entry and slot layouts. `Entry` replaced its
`slot_idx` + `payload_len` pair with the single 64-bit `meta` claim word
(see Entry meta-word encoding), and `SlotHeader` grew from 8 to 16 bytes
to carry `payload_len`. Both drive ring-stride and slot-stride math, so
a version-8 peer would misread every entry and slot. Version 8 itself
changed no struct: it gave `has_waiter` the `WaiterCarrier(2)` value,
which a version-7 publisher would misread as a futex waiter.

A version mismatch is fatal, never negotiated: `open()`,
`attach_open()` and `create_or_open()` throw `VersionMismatch` at once
(`create_or_open()` does not wait for the region to become "ready").
One namespace cannot mix kickmsg builds. Upgrading means stopping the
old processes and unlinking their regions and registry.

```
Header (at offset 0)
┌───────────────────────────────────────────────────────────┐
│  magic (atomic)     0x4B49434B4D534721 ("KICKMSG!")       │
│  version            10                                    │
│  channel_type       PubSub | Broadcast                    │
│  total_size         total mmap size in bytes              │
│  sub_rings_offset   byte offset to first subscriber ring  │
│  pool_offset        byte offset to slot pool              │
│  max_subs           max subscriber slots                  │
│  sub_ring_capacity  entries per ring (power of 2)         │
│  sub_ring_mask      sub_ring_capacity - 1                 │
│  pool_size          number of slots in the pool           │
│  slot_data_size     max payload bytes per slot            │
│  slot_stride        slot_data_size + metadata, aligned    │
│  sub_ring_stride    ring header + entries, aligned        │
│  schema_blob_offset byte offset to the schema blob area   │
│  schema_blob_capacity bytes reserved for the schema blob  │
│  commit_timeout_us  crash detection timeout (microseconds)│
│  config_hash        FNV-1a hash of config (mismatch guard)│
│  creator_pid        PID of the creating process           │
│  created_at_ns      creation timestamp (nanoseconds)      │
│  creator_name_len   length of creator name string         │
│  creator_name[]     variable-length name (debugging)      │
│  schema_state       Unset | Claiming | Set (atomic u32)   │
│  schema_data        SchemaInfo — 512 B, 8 cache lines     │
│  free_top           Treiber stack head (atomic u64)       │
│  steal_count        stale entries stolen by repair (u64)  │
│  identity_hash      logical-identity stamp (u64, 0=unset) │
└───────────────────────────────────────────────────────────┘
  creator_name[]    at sizeof(Header)
  schema blob[]     at schema_blob_offset (cache-line aligned),
                    schema_blob_capacity bytes
  subscriber rings  at sub_rings_offset
  slot pool         at pool_offset
```

Offsets (rather than fixed struct sizes) allow extending the header
without breaking existing readers. The `magic` field is an
`atomic<uint64_t>` written last with `release` during init and polled
with `acquire` by `create_or_open()` to spin-wait until the creator
has finished initialization.


## Payload Schema Descriptor

Kickmsg carries opaque byte buffers on the data path — the library
never interprets a payload. For an IPC system that is exactly what
the hot path needs, but it leaves a real problem at the edges:
**two processes attached to the same region can disagree on what the
bytes mean**, because they were built at different times, from
different sources, or against different message definitions.

The descriptor is an **opt-in, off-hot-path** slot in the header
that lets users detect this disagreement. The library provides the
mechanism (a 512-byte fixed-layout blob with a publish protocol);
the user provides the policy (what fingerprints to compute, what
counts as a mismatch, how to react).

```
SchemaInfo (512 B, 8 cache lines)
┌──────────────────────────────────────────────────────────────┐
│  identity[64]       logical fingerprint (user-defined bytes) │
│  layout[64]         structural fingerprint (user-defined)    │
│  name[128]          null-terminated, for diagnostics         │
│  version            uint32 -- user-defined version number    │
│  identity_algo      uint32 -- schema::Algo tag (0 = unspec.) │
│  layout_algo        uint32 -- schema::Algo tag (0 = unspec.) │
│  flags              uint32 -- reserved bit flags             │
│  blob_hash[64]      schema blob fingerprint (user-defined)   │
│  blob_size          uint32 -- written by the library         │
│  blob_algo          uint32 -- schema::Algo tag (0 = unspec.) │
│  reserved[168]      future fields -- zero on write           │
└──────────────────────────────────────────────────────────────┘
```

**Two-slot design.** Splitting identity (logical type) from layout
(this binary's actual memory layout) lets users distinguish *wrong
type* from *same type, different ABI*: two binaries may agree on
`identity` (same logical Pose) but diverge on `layout` (one added a
field, bumping `sizeof`). The library reports both back via
`SchemaInfo`; callers decide whether ABI skew is tolerable.

**Generous reserve.** 168 bytes of `reserved[]` are zeroed on every
write so future additions (e.g. a creator host string, a descriptor
URL, a signature) don't require another version bump.

**Algorithm tags.** `schema::Algo` assigns well-known values for the
`*_algo` fields (`fnv1a_64`, `xxh64`, `sha256`, `blake3_256`, ...) so
independent teams agree on what a fingerprint is; `digest_size()` and
`algo_name()` let tooling print only the meaningful digest bytes. The
values are stored in shared memory and are never renumbered; tags at or
above `user_base` are left to users. These are tags only -- kickmsg
implements FNV-1a (`kickmsg/Hash.h`) and nothing else, and never checks
a fingerprint against its tag.

### Schema blob

`SchemaInfo` lets peers *detect* disagreement; the schema blob lets a
peer that has never seen the type *parse* it. The blob is opaque bytes
(a `.proto`/`.fbs`/`.msg` text, a JSON schema, a serialized descriptor
set...) stored in its own area between the creator name and the rings:

- **Space is geometry.** `channel::Config::schema_capacity` reserves the
  area at create time and is chained into `config_hash`: a late
  claimer can only write into space the creator reserved, so both sides
  of `advertise_or_join` / `subscribe_or_create` must agree on it, and a
  mismatch fails `create_or_open` like any other geometry field.
- **Published with the descriptor.** The blob rides the same
  `Unset -> Claiming -> Set` claim as `SchemaInfo`
  (`try_claim_schema(info, blob)`, or `cfg.schema` + `cfg.schema_blob`
  at create): the winner writes the blob bytes, then `schema_data`, then
  release-stores `Set`. A reader that acquires `Set` sees both, and both
  are immutable from then on. A crash mid-write wedges at `Claiming`
  exactly like a descriptor-only claim; `reset_schema_claim()` recovers it
  and the next claimant rewrites the whole blob.
- **Size is library-owned, fingerprint is not.** `blob_size` is set from
  the bytes actually written (a caller's value is overwritten) because it
  bounds the reader's copy. `blob_hash` / `blob_algo` are user bytes like
  `identity` / `layout`. `schema::diff` reports `Blob` on `blob_hash`
  and `BlobAlgo` on the tag; it ignores `blob_size`, which a reader's
  expected descriptor cannot know.
- **Hostile bytes.** `schema_blob()` reads `blob_size` once and throws if
  it exceeds the validated local `schema_blob_capacity`; it returns a
  copy, never a view into shared memory. An oversize claim throws
  `std::length_error` before touching the state.

### Publish protocol

The descriptor is published via a three-state atomic (`schema_state`):

```
       try_claim_schema()              memcpy schema_data
    ┌───── CAS ─────────►┌─────────────────────────►┌─────────┐
    │ Unset              │   Claiming               │   Set   │
    │ (state = 0)        │   (state = 1)            │(state=2)│
    └────────────────────┘   payload bytes written  └─────────┘
                             between Claiming and Set
```

- Writer CAS `Unset -> Claiming` (acq_rel). Winner memcpys the blob
  bytes, then the payload into `schema_data`, then release-stores `Set`.
- Reader acquire-loads `schema_state`. If `Set`, the payload is
  stable to read. If `Unset` or `Claiming`, `schema()` returns
  `std::nullopt`.
- Losers of the CAS briefly yield if the observed state is
  `Claiming` (bounded by a small iteration budget so a crashed
  claimant can't wedge callers forever), then return `false` —
  callers read back with `schema()` and apply their own mismatch
  policy.

### Crash-recovery primitive

If a claimant is killed between the `Unset → Claiming` CAS and the
release-store of `Set`, the slot stays wedged at `Claiming` and
every future `try_claim_schema()` returns `false` after its bounded
wait. `SharedRegion::reset_schema_claim()` is the operator-driven
recovery: it atomically CASes `Claiming → Unset` so a new claim can
proceed. This mirrors the safety contract of `reset_retired_rings()`
— **not safe under live traffic**; only call after confirming the
original claimant is gone, otherwise a slow-but-alive writer could
still finish its memcpy and release-store `Set` while a new claim
is concurrently reusing the slot, producing torn bytes.

At `SharedRegion::create()` time the creator is the single writer
and no concurrent reader can observe the region yet (the `magic`
sentinel is published last), so `cfg.schema` is written directly
and `schema_state` is stamped `Set` with a relaxed store. The
state machine only matters for late claims against an already-live
region.

### Scope

- **Not on the hot path.** Readers consult the descriptor at
  connect time (a handful of times per process lifetime), never on
  `send` / `receive`. The 512 B blob lives on its own cache lines
  and never shares a line with `free_top` or any ring header.
- **Orthogonal to `config_hash`.** Schema presence/absence (descriptor
  and blob contents) does not participate in the geometry hash, so a
  typed publisher can share a region with an untyped subscriber as long
  as the channel geometry matches. Only `schema_capacity`, which moves
  the rings, is geometry. Users opt in to schema enforcement on their
  own terms.
- **Library is policy-agnostic.** `try_claim_schema()` returning
  `false` is not an error — it just says "someone else got there
  first, here's what they wrote, you decide." The library never
  throws on schema grounds.

Layout version history since the schema descriptor (v4): v5 added
the cross-process runtime counters to `SubRingHeader`
(`dropped_count`, `lost_count` -- see the Subscriber Ring section);
v6 added the ring owner identity (`owner_pid`, `owner_starttime`)
that `reclaim_dead_rings()` keys on; v7 changed the entry commit
protocol (position-tagged locks, skip markers -- see the
sequence-word encoding below) and added `steal_count` and
`identity_hash` to the header; v10 added the schema blob area
(`schema_blob_offset`, `schema_blob_capacity`, and the `blob_*` fields
of `SchemaInfo`). Each bump changes the in-memory
meaning of shared bytes, so mixed-version binaries cannot share a
region; mismatches are rejected at `open()` by the version check.

The blackboard has no schema slot in v1: its values are per-key and
heterogeneous, so one descriptor per region would describe nothing.
Users who need it can carry a type tag in the value bytes.


## Treiber Free Stack

The slot pool is managed as a lock-free Treiber stack. Each free slot's
`next_free` field points to the next free slot, forming a singly-linked
list. The stack head (`free_top` in the Header) is a 64-bit atomic
packing a 32-bit generation counter and a 32-bit slot index to prevent
ABA.

```
free_top [gen:17 | idx:3]
     │
     ▼
  Slot[3]  ──next──▶  Slot[8]  ──next──▶  Slot[14]  ──next──▶  INVALID
  rc:0                rc:0                 rc:0
```

- **Pop** (allocate a slot): CAS `free_top` from `[gen|head]` to
  `[gen+1|head.next]`. The generation increment prevents ABA.
- **Push** (release a slot): CAS `free_top` from `[gen|head]` to
  `[gen+1|slot]` after setting `slot.next = head`.

**Accepted ABA bound.** The generation is 32-bit, so the ABA window is not
formally closed: it requires a thread to read `free_top`, stall, and then
have exactly 2^32 push/pop operations complete (returning the head to the
same `[gen|idx]`) before it resumes its CAS. At realistic pool churn that is
on the order of tens of seconds of uninterrupted contention landing inside a
single preemption of one thread -- astronomically unlikely, and no real
workload approaches it. We accept this rather than pay for a 128-bit DWCAS
(`cmpxchg16b` / `LDXP`-`STXP`), which is not lock-free in the `std::atomic`
sense on every target and costs on the hot alloc/free path. If a future
target makes the window reachable, widen `free_top` to a 128-bit tagged
pointer (a `VERSION` bump).


## Subscriber Ring

Each ring is a fixed-size circular buffer of `Entry` records. An entry
is two atomic 64-bit words: a `sequence` (commit barrier and seqlock)
and a `meta` word carrying the entry's claim on a pool slot, tagged
with the position that wrote it. The payload length lives in the slot
itself, not the entry -- see the meta-word encoding below.

```
+----------------------------------------------------------------+
| Ring[0]: state=Live, in_flight=0, write_pos=42                 |
|                                                                |
|   idx   sequence   meta (tag:40 | slot+1:24)                   |
|   ---   --------   -----------------------                     |
|     0         37        37 |  6                                |
|     1         38        38 | 13                                |
|     2         39        39 |  1                                |
|     3         40        40 |  8                                |
|     4         41        41 |  3                                |
|     5         42        42 | 12       <-- newest               |
|     6         35        35 | 10       <-- stale                |
|     7         36        36 |  2       <-- stale                |
+----------------------------------------------------------------+
```

- **Capacity** must be a power of 2 (index masking: `pos & (cap - 1)`).
- **state_flight** (atomic uint32): packed `[in_flight:30 | state:2]`.
  State bits: `Free(0)`, `Live(1)`, `Draining(2)`, `Reclaiming(3)`.
  In_flight bits: number of publishers currently admitted to this ring.
  Packing into a single variable eliminates cross-variable ordering
  concerns: the publisher's CAS atomically checks state and increments
  in_flight, so acquire/release is sufficient (no seq_cst needed).
- **write_pos** (atomic uint64): monotonically increasing position counter.
  Publishers claim positions via `fetch_add` (unconditional, O(1)).
- **has_waiter** (atomic uint32): which wake this subscriber is parked
  for, cleared after. `WaiterNone(0)` skips the syscall entirely,
  `WaiterFutex(1)` takes `futex_wake_all`, `WaiterCarrier(2)` asks for the
  channel's carrier instead. The publisher reads it in the ring loop it
  already runs and ORs the carrier cases together, so a publish sends one
  carrier signal however many rings asked. Keeping the mode per-ring is
  also what makes it recoverable: a subscriber killed while parked has it
  cleared by `clear_owner()` when its ring is reclaimed, which a
  channel-wide counter could not be.
- **dropped_count** (atomic uint64): cumulative count of publisher
  delivery drops on this ring — incremented whenever the two-phase
  commit CAS lock fails and the publisher falls through to the self-
  repair / drop path. Cross-process visible; the per-Publisher
  `dropped()` accessor reports the same events but counted per
  instance.
- **lost_count** (atomic uint64): cumulative count of subscriber
  losses on this ring — bumped on every `++lost_` site (drain-ahead
  skip, stale-overwrite, invalid-slot, unpinnable, seqlock miss).
  Cross-process visible; `Subscriber::lost()` reports the same events
  per instance.
- **Sequence number** is monotonically increasing (`pos + 1`), used as a
  seqlock for data consistency validation and as a commit barrier between
  publishers. The word is tag-encoded (see the encoding table below).
- Stale entries (sequence < subscriber's expected) are detected and
  reported as lost messages.

`write_pos`, `has_waiter`, `dropped_count`, `lost_count` all share one
cache line: the hot path already owns this line when incrementing
`write_pos`, so bumping the counters on a rare drop/loss adds no new
coherency traffic.  Different rings target different lines (128 B
stride), so publishers/subscribers on distinct rings never contend.

### Ring hand-off

`Free` **with `in_flight == 0`** is the single publication point for a
ring's tenancy: it is the exact `state_flight` value a claimant CASes from,
so producing it is what hands the ring over. What the ring says about its
tenant -- `owner_pid`, `owner_starttime`, and the `has_waiter` mode it was
parked for -- is retracted by `clear_owner()` *before* that value is
published. Nothing is written to the ring afterwards.

Three paths produce it, and the ordering means something different in each:
a subscriber releasing (`release_ring`) and a sweeper reclaiming a dead
owner (`reclaim_dead_rings`) both publish the `Free` state itself, while an
operator reset (`reset_retired_rings`) finds a ring **already** `Free` --
retired at `in_flight > 0` by a crashed publisher, and unclaimable for
exactly that reason. There the store that zeroes `in_flight` is the
hand-off, and retracting before it is what keeps the rule uniform.

Retracting after publishing `Free` races the next claimant: it can CAS to
`Live` and write its own `owner_pid`, and the departing tenant's stores
then erase it -- leaving a ring that is logically owned by one process and
attributed to none.

The cost is a crash *inside* the retract-then-publish window, which leaves
a `Draining` ring with `owner_pid == 0`. `reclaim_dead_rings()` skips it,
so it leaks until an operator resets it. That is the deliberate trade: one
leaked ring, against a live ring whose owner is silently wrong. Closing it
too would need the release itself to be a CAS with a recovery rule for
`Draining` + `owner == 0`.

A ring carries no wake address, so a hand-off can never strand one: the
carrier belongs to the channel, not to whoever holds the ring.

### Waking on a descriptor

`futex_wait` blocks on one word and composes with nothing else, which is
useless to a caller that must also watch a socket.  A **wake backend** is
the alternative: a `Waker` opens a descriptor, `wait_descriptor(sub)` hands
it to the caller's own `poll`/`epoll`/`kqueue` loop or to a `WaitSet`, and
the publisher makes it readable.

The backend is **injected into both ends by the caller** -- the
subscriber's through `Subscriber::attach()`, the publisher's through the
`Publisher` constructor -- and carries its own address.  Nothing about it
is written to, read from, or negotiated through shared memory.  That is
what keeps a peer from influencing where a wake is sent: a publisher's
destination comes from an object built in its own process, so a corrupt or
hostile region cannot redirect it, and there is no address for a ring
hand-off to strand.  Wiring only one end is a caller error, and a quiet
one -- the subscriber simply waits out its own deadline.

The shipped backend is `UdpMulticastBackend`: loopback UDP multicast, one
datagram waking every subscriber at once.  The carrier modes are ORed
across the ring loop the publisher already runs and signalled once
afterwards, so a send makes **one** `sendto` however many are parked.

That is one *syscall*, not one unit of work: the kernel still replicates
the datagram to every joined socket, so the cost grows with the number of
parked subscribers much as the futex path's per-ring `futex_wake_all`
does.  Measured on loopback, the carrier stays roughly 1--1.5 us per
publish above the futex path at every fan-out.  The reason to reach for it
is that a descriptor **composes** -- with a socket, a timer, another
channel -- which a futex word cannot.  On a single channel with nothing
else to watch, `receive()` is both simpler and faster.

Give each channel its own instance. POSIX receivers bind to the multicast
group, so unrelated traffic on the same port does not wake them. Windows
receivers bind to `INADDR_ANY` and may wake spuriously on a port collision.

Both ends derive the group and port from the same name, or from the channel
identity stamped by `Node` via `for_topic`, `for_broadcast`, or `for_mailbox`.
That identity includes the channel kind and namespace; mailboxes also include
the owner. Different identities can still hash to the same UDP address.

The park protocol is the same Dekker pair as the futex path, with one
extra constraint.  `arm_wait()` samples `write_pos` **before** deciding the
ring is empty, then stores `WaiterCarrier`, fences seq_cst, and re-reads.
Sampling after the emptiness decision would fold a concurrent publish into
the snapshot: the re-read would match, and the ring would park on a wake
the publisher never sent, having read `has_waiter` while it was still
`WaiterNone`.  `receive()` survives that ordering only because the kernel
re-checks the word inside `futex_wait`; a descriptor has no such re-check,
so the ordering is the whole guard.  `disarm_wait()` drains a Waker it
privately owns and leaves a shared one to its owner, or one subscriber
would swallow another's wake.

`wait_any()` waits on a whole set by polling every distinct descriptor the
set holds -- any number of them; only the buffer they are gathered into is
bounded.  A Subscriber with no descriptor cannot be spoken for by that
poll, so the wait caps at `wait_any()`'s poll cap and the loop re-arms on
its behalf.  A ring whose head is claimed but uncommitted fires no wake of any
kind, and caps the wait the same way.

Both caps are decided by the **arming pass itself**, not by a scan before
it.  A separate scan could observe `Armed` where `arm_wait()` goes on to
see `Poll` -- a publisher claiming the head in between -- and that
Subscriber then neither arms nor caps, so a commit that fires no wake
would cost the caller's whole deadline.

### Entry sequence-word encoding

Each entry's 64-bit `sequence` packs a 2-bit tag (bit 63 = lock bit,
bit 62 = repair bit) and a 62-bit value:

```
[tag:2 | value:62]
  00  committed       word is pos + 1; the meta word names the payload
  01  skip marker     word carries pos + 1; committed but EMPTY --
                      no payload ever arrived at this position
  10  locked          a publisher is mid-commit at pos
                      (position-tagged lock, unique per position)
  11  repair-locked   a repairer owns the entry mid-steal
```

Lock values are unique -- a position is claimed by exactly one
publisher, which locks it at most once -- so an unchanged lock value
across a full timeout window proves a single holder spanned it: the
staleness proof every steal relies on.

Stolen entries are committed as **skip markers**, not plain
sequences: no payload was ever committed at that position, so a
subscriber counts a skip-marked position as one lost message. A steal
leaves the meta word alone; the victim cannot damage it, because the
victim's own write is a compare-exchange guarded by the ordering rule
below.

### Entry meta-word encoding

`Entry::meta` stores the position tag and slot claim in one atomic word:

```
[tag:40 | slot + 1:24]
  tag   low 40 bits of pos + 1
  slot  pool index + 1; zero means no claim
```

Each claim owns one slot reference. Replacing or clearing the claim transfers
the duty to release that reference. A publisher may replace only an older
position's claim, using CAS. A delayed publisher therefore cannot overwrite
a newer entry. Tag comparisons require positions less than 2^39 apart.

Repair keeps the claim even when it changes the sequence to a skip marker.
The next publisher or drainer releases it. A zeroed entry has no claim, and
the 24-bit slot field limits `pool_size` to `MAX_POOL_SIZE`.

### Validated geometry snapshot

Creation and opening both bound what the 32-bit hot-path fields can
represent: `max_payload_size <= MAX_PAYLOAD_SIZE` (`INT32_MAX`, the
`SlotHeader::payload_len` width and the `send()` return range) and
`max_subscribers <= MAX_SUBSCRIBERS` (65535, so the refcount preset of
`max_subs` leaves headroom for `SampleView` pins).

After creation or validation, each handle copies the header's offsets,
strides, counts, and size limits into local `Geometry`. Pointer arithmetic
uses this copy because peers can still modify the shared header. This
covers `SharedRegion`'s own diagnostic and recovery walks (`diagnose`,
`stats`, `info`, the repair and reclaim primitives) as well as publishers
and subscribers. `info()` re-bounds the live `creator_name_len` against
the validated tail `[sizeof(Header), schema_blob_offset)`, and
`schema_blob()` re-bounds the live `blob_size` against the validated
`schema_blob_capacity`. `sub_ring_at`, `slot_at` and `treiber_pop` take a
`Geometry` (or an explicit pool base and stride), never a `Header`, so the
shared fields have no path into pointer arithmetic. `SampleView` stores
the slot pointer already resolved by its subscriber.

Counters, `free_top`, and ring/entry atomics remain shared.

### Subscriber join and visibility window

A subscriber joins by CAS-ing a Free ring to Live. The CAS expects
exactly `Free | in_flight=0` (packed value 0). A ring stuck at
`Free | in_flight>0` (from a crashed publisher whose subscriber
teardown timed out) stays retired until the operator calls
`reset_retired_rings()` to recover it.

Direct acceptance of non-zero in_flight would be unsafe: the packed
`state_flight` layout means a late `fetch_sub(IN_FLIGHT_ONE)` from
a slow publisher would underflow into the state bits, corrupting
the ring for the new subscriber. Force-resetting in_flight to 0
would also be unsafe: `commit_timeout` is a heuristic, not proof
of death. A slow-but-alive publisher could still execute its
pending `fetch_sub`, causing the same underflow.

**Publisher self-repair**: when a publisher times out on a stuck
entry, it heals the entry in place (a CAS steal, then a skip-marker
commit) so the next publisher at that position succeeds without
timeout. This handles both Case A (stale position-tagged lock, only
when one lock value provably spanned the whole timeout) and Case B
(stale entry >1 wrap behind).
The operator primitives `repair_locked_entries()` and
`reset_retired_rings()` remain available for defense-in-depth and
health monitoring, but most crash residue is now self-healed by
publishers on the hot path.

**Ordering invariant**: the subscriber reads `write_pos` BEFORE the
CAS to Live (`Subscriber.cc`: `write_pos.load(acquire)` then
`state_flight.compare_exchange_strong(Free, Live, acq_rel)`), and
reads it AGAIN after winning the CAS. The two reads serve different
purposes:

- The pre-CAS value becomes `start_pos_`, the drain floor. Once the
  ring is Live, publishers can immediately `fetch_add(write_pos)`,
  racing with the read; capturing first guarantees `start_pos_ <= any
  position a publisher can claim after seeing Live`. Without that,
  `drain_unconsumed`'s window `[start_pos_, wp)` could miss entries
  committed between the CAS and the read -- a refcount leak.
- The post-CAS value seeds `read_pos_` (the larger of the two reads
  wins). The pre-CAS value can be stale -- there is no happens-before
  edge to the previous tenant's final position -- and consuming from
  it would replay messages left over from the previous tenancy.

**Anyone editing the Subscriber constructor must preserve this order.**

A newly joined subscriber may miss a small number of in-flight
publishes during the visibility window right after attachment:
publishers using a relaxed pre-check may still see the ring as
non-Live (stale read). Steady-state delivery begins once all
publishers observe the ring as Live.

**A subscriber therefore never sees anything published before it
attached** -- there is no replay and no last-value latch on a channel,
by design. When what you need is state rather than a stream (a node's
lifecycle, a mode, a calibration) use a [Blackboard](#blackboard)
instead: a late reader there observes the current value of every key the
instant it attaches.


## Publish Flow

Any publisher can call `send()`, or reserve a slot with `allocate()`,
write the payload into it, and `publish(len)`. Multiple publishers may race
concurrently on the same channel.

`allocate()` returns an `AllocatedSlot` that owns the reservation:
destroying it unpublished returns the slot to the pool, and it refuses
to publish once a later `allocate()` has superseded it. Moving the
`Publisher` invalidates its handles too, and returns the reservation to
the pool at once, since no handle can publish it any more. A caller fills
the slot in place through `data()` (up to `max_size()` bytes), or copies
bytes it already has with `write()`, then commits with `publish(len)`.

```
Publisher
   |
   v
1. treiber_pop(free_top)           Allocate a slot from the free stack.
   -> Slot[3]                      CAS on free_top (ABA-safe).
   |
   v
2. memcpy payload -> Slot[3].data  Write payload into the slot.
   |
   v
3. Slot[3].refcount = max_subs     Pre-set to max subscriber count.
   |                               Done BEFORE publishing to any ring, so
   |                               the slot cannot be freed prematurely.
   v
4. For each Ring[i]:
   |
   |-- Relaxed pre-check:           Skip obviously non-Live rings with a
   |     state_flight (relaxed)     single relaxed load (no RMW atomic).
   |     if state != Live:          A stale read may miss a just-joined
   |       excess++, continue       subscriber (acceptable — lossy).
   |                                The CAS below catches false positives.
   |
   |-- CAS admission on             Atomically verify state==Live and
   |   state_flight (acq_rel):      increment in_flight in one CAS.
   |     old + IN_FLIGHT_ONE        Packed state_flight: single-variable
   |                                CAS atomically checks state AND bumps
   |     if state changed to        in_flight. acquire/release is sufficient
   |     non-Live during CAS:       (no seq_cst, no cross-variable ordering).
   |       excess++, continue
   |
   |-- fetch_add(write_pos, 1)     Claim position 42. Unconditional:
   |                                O(1) under contention, compiles to
   |                                a single LDADDAL on AArch64 (LSE).
   |
   |-- If ring full (wrap):
   |     wait_for_commit()         Spin-wait (check clock every 1024
   |     |                         iterations) up to commit_timeout
   |     |                         (default 10 ms).
   |     |-- Committed:            Proceed to the lock CAS. The previous
   |     |                         occupant's slot is released AFTER the
   |     |                         claim take-over succeeds, from the
   |     |                         word it replaced (see below).
   |     '-- Timeout (crash or     Records whether ONE position-tagged
   |          stall):               lock value spanned the whole wait —
   |                                the proof self-repair needs before
   |                                stealing the lock.
   |
   |-- Two-phase commit:
   |   |
   |   | Phase 1 - CAS lock:
   |   |   CAS entry.sequence       CAS from the OBSERVED previous value
   |   |     observed ->             -- a plain commit at prev_seq OR a
   |   |     seq_lock(pos)           skip marker carrying prev_seq -- to
   |   |                             seq_lock(pos), the position-tagged
   |   |                             lock [tag:2|pos:62]. This exclusively
   |   |                             owns the entry: no other publisher
   |   |                             can CAS from a lock value since they
   |   |                             expect an unlocked word at prev_seq,
   |   |                             and every locker's value is unique
   |   |                             (one publisher per position, locks
   |   |                             at most once). Whether the
   |   |                             predecessor was a skip marker is
   |   |                             remembered for the slot release
   |   |                             below.
   |   |   Retry up to 64 times     If another publisher holds the lock,
   |   |     if locked               reload and retry. The holder will
   |   |                             release quickly (two relaxed stores
   |   |                             + one CAS commit).
   |   |   If unlocked but not       Entry was committed by another
   |   |     at prev_seq             writer. Lock failure path below.
   |   |
   |   | Lock failure:
   |   |   Self-repair:             Steal a provably-stale entry (lock
   |   |     CAS to seq_repair(pos)  value stable across the whole wait,
   |   |     store INVALID_SLOT      or committed >1 wrap behind) and
   |   |     commit seq_skip(pos)    commit it as an EMPTY SKIP MARKER so
   |   |                             the NEXT publisher at this position
   |   |                             succeeds without timeout. The CAS
   |   |                             backs off if a live writer wins.
   |   |                             Do NOT release any slot -- the entry
   |   |                             was never ours, and its claim word
   |   |                             still names whatever it referenced.
   |   |   abandon_delivery():      Count the drop, then release
   |   |     dropped_count++         admission -- this ring's in_flight
   |   |     state_flight.fetch_sub  was incremented at CAS admission and
   |   |       (IN_FLIGHT_ONE, rel.) must be decremented on every exit
   |   |     Dekker wake             path, otherwise the subscriber
   |   |       (fence + has_waiter   destructor spin-waits forever.
   |   |        + futex_wake_all)    Then the SAME wake as the success
   |   |                             path: write_pos already advanced
   |   |                             (the position may now carry a skip
   |   |                             marker), so without the wake a
   |   |                             parked subscriber sleeps out its
   |   |                             full timeout.
   |   |   excess++, continue
   |   |
   |   | Early-out:
   |   |   reload entry.sequence    Avoid work if the lock was stolen.
   |   |   if not ours: drop        The metadata CAS below guards late writes.
   |   |
   |   | Take the claim over:
   |   |   my = meta_pack(pos, 3)   Compare-exchange, looping while the
   |   |   while meta_precedes      observed word precedes our position.
   |   |     (old, pos):            Failure means a newer publisher owns
   |   |     CAS meta old -> my     the entry: our slot ref is still ours,
   |   |   if not taken: drop,      so we count it in `excess` and drop.
   |   |     excess++, continue     Only older position tags may be replaced.
   |   |
   |   | Release the previous occupant:
   |   |   biased = slot of old     The word we replaced hands us the
   |   |   if biased != 0:          previous occupant's reference. A
   |   |     release_slot(biased-1) drained entry and a never-written one
   |   |                             both read as "no slot", so neither
   |   |                             needs a special case, and a skip
   |   |                             predecessor needs none either: the
   |   |                             tag says whose metadata it is.
   |   |
   |   | Phase 2 - CAS commit:
   |   '   CAS entry.sequence       CAS, not a blind store: fails only if
   |         seq_lock(pos) -> 43     a repairer stole the lock after we
   |                                 took the claim over. No `excess` on
   |                                 that path -- the entry now holds our
   |                                 reference and the next publisher here
   |                                 releases it; counting it would
   |                                 double-free. We record a drop
   |                                 (abandon_delivery).
   |                                 Release on success: subscribers and
   |                                 future publishers at this position
   |                                 see all preceding stores.
   |
   |-- state_flight.fetch_sub       Release admission — subscriber
   |     (IN_FLIGHT_ONE, release)   destructor can now observe
   |                                in_flight == 0.
   |
   '-- if has_waiter:               Conditional wake: skip the syscall
         futex_wake_all(write_pos)  when no subscriber is blocking. A
                                    seq_cst fence precedes the has_waiter
                                    load and pairs with one before the
                                    subscriber's futex_wait, ordering the
                                    write_pos fetch_add ahead of the load.
                                    This is a Dekker StoreLoad pair: with
                                    relaxed ordering alone a weakly-ordered
                                    CPU could read has_waiter == 0 stale
                                    and drop the wake to an already-parked
                                    subscriber (lost wakeup until timeout).
                                    x86's locked RMW fences implicitly;
                                    ARM does not, hence the explicit fence.
                                    has_waiter also names WaiterCarrier:
                                    those are ORed across the ring loop and
                                    woken once, after it.

5. Batch excess: fetch_sub(excess) on slot refcount.
   One atomic RMW for all non-delivered rings, instead of N
   individual decrements. Safe because Free rings have no drain
   to race with, and Draining rings where CAS failed never
   admitted us (in_flight was never incremented).
```

### Why a two-phase commit?

Without the lock, two publishers that CAS `write_pos` to adjacent
positions could interleave their claim and `sequence` stores on
overlapping entries (after a ring wrap). The position-tagged lock
prevents this: only one publisher at a time drives an entry to a
commit, and the final CAS commit of the real sequence makes the entry
visible atomically — or fails, detectably, if the lock was stolen.

The lock alone is not enough, because a publisher can stall while
holding it and have it stolen. That is why the claim word is taken
over by compare-exchange under the position-ordering rule rather than
stored: the lock orders the common case, the claim protocol is what
holds when the lock has been taken away.

Subscribers treat any locked value the same as "not yet committed"
and return `nullopt`, so the lock is invisible to them except as a
brief delay.

### Why pre-set refcount before publishing?

If we incremented refcount one ring at a time, a fast eviction on
Ring[1] could drop the slot's refcount to 0 and free it before we've
even published to Ring[2]. Pre-setting to `max_subs` ensures
the slot stays alive for the entire publish loop. Skipped rings
(non-Live) release their reference inline inside the loop.

### What does "evict" mean for refcount?

Eviction decrements by 1, not sets to 0. Each ring holds **one
reference** to the slot. When a ring entry is overwritten, only that
ring's reference is released:

```
Slot[5] refcount = 2   (Ring[0] and Ring[1] both reference it)

Ring[0] wraps -> evicts Slot[5]:
  refcount.fetch_sub(1) -> was 2, now 1
  1 != 0 -> slot stays alive (Ring[1] still references it)

Ring[1] subscriber reads Slot[5]:
  refcount.fetch_sub(1) -> was 1, now 0
  0 -> treiber_push(Slot[5]) back to free stack
```


## Subscribe Flow

Each subscriber reads from its own ring. The read position is
process-local (not in shared memory), so there is no
reader-reader or reader-writer contention on it.

```
Subscriber X (read_pos_ = 41, local)
   |
   v
1. write_pos(42) > read_pos_(41)?   Check for new data.
   Yes -> data available.           No -> return nullopt or futex_wait.
   |
   v
2. entry = entries[41 & mask]        Read the ring entry.
   seq1 = entry.sequence (acquire)
   |
   |  Five outcomes:
   |
   |-- seq1 == expected (42)         Data ready -> proceed to read.
   |
   |-- seq1 is a skip marker         A repair stole this position from a
   |     carrying expected (42)      stalled publisher. Committed but
   |     lost_++                      EMPTY: the metadata is untrustworthy
   |     read_pos_++                  by design and never read. Count one
   |     continue                     lost, retry next entry.
   |
   |-- seq1 > expected (42)          Subscriber fell behind. The entry
   |     lost_++                      was overwritten while we weren't
   |     read_pos_++                  looking. Count one lost, retry next
   |     continue                     entry. (Falling more than a full
   |                                  ring behind is detected earlier,
   |                                  against write_pos, and skipped in
   |                                  bulk.)
   |
   |-- seq1 is a lock value          A publisher is mid-commit on this
   |     return nullopt               entry. Come back later.
   |
   '-- seq1 < expected (42)          Entry not yet committed. A publisher
         return nullopt               claimed this position (write_pos was
                                      incremented) but hasn't stored the
                                      sequence yet. Come back later.
                                      Not a deadlock: if the publisher
                                      crashed, the next publisher at this
                                      position eventually steals the entry
                                      (after commit_timeout) and commits a
                                      skip marker, which the skip path
                                      above consumes.
   |
   v
3. Read the entry's claim word (acquire). Its tag must name this
   position, else count the entry as lost; then take the slot index.
   The acquire orders a newer publisher's sequence lock before the
   seq2 recheck below, and the tag rejects a claim left by any other
   position or by corrupt peer bytes.
   |
   |---- Both modes: refcount pin-----------------------------------|
   |                                                                |
   |  Both try_receive() and try_receive_view() pin the slot        |
   |  via CAS before reading data. This prevents the publisher      |
   |  from freeing the slot while the subscriber reads it.          |
   |                                                                |
   |  CAS Slot.refcount: rc -> rc+1   Pin the slot (only if         |
   |    (retry while rc > 0)          rc > 0, i.e. slot alive)      |
   |    (if rc == 0: slot freed       between seq1 read and         |
   |     between seq1 and now,        now. Count as lost.)          |
   |     skip as lost message)                                      |
   |                                                                |
   |  seq2 = entry.sequence (acquire)  Seqlock validation: if       |
   |  seq2 == seq1?                    the entry was overwritten    |
   |    -> yes: pin valid              after we pinned, the         |
   |    -> no:  undo pin, count lost   claim may be stale.          |
   |                                                                |
   |  payload_len = Slot.payload_len   Read only once the seqlock   |
   |  bounds-check it, else lost       has confirmed the entry      |
   |                                   still names this slot: the   |
   |                                   length lives in the slot,    |
   |                                   so before that point it      |
   |                                   could belong to whoever      |
   |                                   recycled it.                 |
   |                                                                |
   |---- Copy mode: try_receive()-----------------------------------|
   |                                                                |
   |  memcpy Slot[slot_idx].data -> local recv_buf_                 |
   |  Unpin: refcount.fetch_sub(1)                                  |
   |    If refcount -> 0: treiber_push(slot)                        |
   |  read_pos_++                                                   |
   |  return SampleRef { recv_buf_, payload_len }                   |
   |                                                                |
   |  Note: SampleRef points into recv_buf_ (subscriber-local       |
   |  buffer). Calling try_receive() again overwrites it.           |
   |  Copy data from SampleRef before the next call.                |
   |                                                                |
   |---- Zero-copy mode: try_receive_view()-------------------------|
   |                                                                |
   |  read_pos_++                                                   |
   |  return SampleView { Slot, payload_len }                       |
   |    |                                                           |
   |    '--> ~SampleView():                                         |
   |         refcount.fetch_sub(1)                                  |
   |         if refcount -> 0: treiber_push(slot)                   |
   |                                                                |
   |  SampleView holds a direct pointer into shared memory.         |
   |  The refcount pin keeps the slot alive until the view          |
   |  is destroyed. Best for large payloads where memcpy            |
   |  would dominate latency.                                       |
   '----------------------------------------------------------------'
```


## Slot Lifecycle

A slot goes through the following states:

```
  FREE (in Treiber stack, refcount = 0)
    │
    │  treiber_pop() by publisher
    ▼
  WRITING (publisher owns it, refcount = 0)
    │
    │  publish(): refcount = max_subs, push index to Live rings
    ▼
  PUBLISHED (referenced by N ring entries and/or SampleViews)
    │
    │  Sources of refcount decrement (one per ring):
    │  - Non-Live ring skip         (publisher releases inline when
    │                                state != Live during admission)
    │  - Ring overflow eviction     (publisher evicts oldest entry)
    │  - drain_unconsumed()         (subscriber destructor releases
    │                                the ring's reference for all
    │                                entries in the live window)
    │
    │  Note: try_receive() pins (rc+1) and unpins (rc-1) the slot
    │  during memcpy — net zero. The ring's original reference is
    │  released later by eviction or drain, not by try_receive().
    │
    │  Additional pin source:
    │  - ~SampleView() destruction  (zero-copy pin released)
    │
    │  Each decrement is fetch_sub(1). Only the one that
    │  transitions refcount from 1 → 0 pushes to the free stack.
    ▼
  refcount hits 0
    │
    │  treiber_push() by whoever did the last fetch_sub
    ▼
  FREE (back in Treiber stack)
```


## Crash Resilience

A publisher can crash at any point during `publish()`. The design
ensures that the channel **never deadlocks**, at the cost of bounded
resource leaks.

### Crash points

```
Crash point                        Consequence
─────────────────────────────────────────────────────────────────────
After treiber_pop, before          Pool slot orphaned (popped but
  refcount pre-set                 never published: refcount 0, off
                                   the free stack, in no ring).
                                   Bounded: 1 slot per crash.
                                   Recovered by reclaim_orphaned_
                                   slots() via its free-stack
                                   membership walk.

After refcount pre-set, during     Refcount was set to max_subs but
  the ring-push loop (delivered    only k out of N rings were visited
  to k of N rings)                 before the crash. Rings visited
                                   before the crash released their
                                   reference (inline for non-Live, or
                                   via eviction/consumption for Live).
                                   Remaining (max_subs - k) references
                                   are never released by normal paths;
                                   the slot is leaked until reclaim_
                                   orphaned_slots() reclaims it (once
                                   the k ring entries have been
                                   consumed or evicted).

After CAS on write_pos, before     Two sub-cases depending on whether
  sequence store (the dangerous    the publisher reached the CAS lock:
  window)
                                   Case A -- crash after CAS lock
                                   (entry stuck at a position-tagged
                                   lock): next publisher at this
                                   position waits commit_timeout,
                                   observes one stable lock value across
                                   the whole wait, steals the entry
                                   (CAS) and commits it as a skip
                                   marker. The external
                                   repair_locked_entries() does the
                                   same with a grace re-check.

                                   Case B -- crash before CAS lock
                                   (entry still at the previous
                                   cycle's committed sequence):
                                   Next publisher at this position
                                   also waits commit_timeout and drops.
                                   repair_locked_entries() detects the
                                   entry is more than one full wrap
                                   behind and skip-commits it.

                                   In both cases the position ends as
                                   a skip marker: the subscriber
                                   counts it as one lost message
                                   without reading the metadata, and
                                   any slot ref the stale entry held
                                   is recovered by
                                   reclaim_orphaned_slots. (The
                                   repair's INVALID_SLOT store is a
                                   diagnostic only -- nothing trusts
                                   metadata under a skip tag.)

After sequence store               No issue. Entry is committed.
                                   Subscribers can read it normally.
```

### Timeout mechanism

When a publisher wraps around to a ring entry that was previously
claimed but never committed, it calls `wait_for_commit()`:

```
wait_for_commit(entry, expected_seq, timeout):
    first = entry.sequence (acquire)
    deadline = now() + timeout
    loop (check clock every 1024 iterations):
        seq = entry.sequence (acquire)
        if seq is not locked and seq_pos(seq) >= expected_seq:
            return {seq, stable_lock: false}      (committed -- a plain
                                                   commit or skip marker)
        if now() >= deadline:
            return {seq, stable_lock: first is locked and seq == first}
```

The function waits out locked entries because another publisher is
mid-commit and will release shortly. `stable_lock` records that ONE
position-tagged lock value was observed at both ends of the full
window: a position is claimed by exactly one publisher and locked at
most once, so this proves a single holder exceeded the commit budget.

On timeout, the publisher:
1. Attempts the CAS lock -- if it fails, the publisher **self-repairs**:
   it steals a provably-stale entry (stable lock, or committed >1 wrap
   behind) with a CAS to `seq_repair(pos)` and commits it as a skip
   marker (`seq_skip(pos)`: tag 01, word carrying pos + 1) so the next
   publisher at this position succeeds without paying the timeout. The
   CAS backs off if a live writer commits first. A stolen-from
   publisher that was merely slow records a drop instead of corrupting
   the entry: its claim take-over is refused by the position-ordering
   rule no matter how late it resumes, and its CAS commit then fails.
   The victim's write is harmless by construction, not by timing.
2. Drops delivery for this ring and moves to the next subscriber ring.
   Every drop path ends in `abandon_delivery()`, which mirrors the
   success path's Dekker wake (seq_cst fence, `has_waiter` check,
   `futex_wake_all`): `write_pos` already advanced, so without the
   wake a parked subscriber would sleep out its full timeout on a
   position that will never plainly commit. The ring resumes normal
   operation on the next wrap.

The timeout is configurable per channel via `channel::Config::commit_timeout`
(default: 10 ms). The tradeoff:

- **Shorter timeout** → faster recovery after a crash, but higher risk
  of falsely evicting a slow-but-alive publisher under heavy scheduling
  pressure (RT preemption, CPU throttling, etc.).
- **Longer timeout** → safer under load, but adds worst-case latency
  whenever a publisher truly crashed mid-commit and a ring wraps to
  the abandoned position.

### How the subscriber recovers

The subscriber never deadlocks either. If a publisher crashes
mid-commit:
1. The subscriber sees `seq < expected` or a locked value
   and returns `nullopt` (data not ready yet)
2. Eventually another publisher wraps to the same position, times
   out on `wait_for_commit`, and either commits its own payload via
   the two-phase commit or steals the entry as a skip marker
3. The subscriber then sees `seq > expected` (skip-ahead path) or a
   skip marker at exactly `expected` (one message lost, metadata
   never read), counts the loss, and resumes

While the head position is claimed-but-uncommitted, a blocking
`receive()` cannot park on the futex: it watches `write_pos`, and
the commit itself produces no futex edge. It polls instead -- a
bounded yield burst (64 spins), then 100 us naps until the entry
commits or the timeout expires -- so a crashed publisher costs naps,
not a hot spin for the whole timeout.

### Leak classes

There are two distinct classes of slot leaks:

```
Class   Cause                              Stuck state
───────────────────────────────────────────────────────────────────────
A       Subscriber destructs while         Ring in Draining/Free state,
        entries remain unconsumed.         entries committed, refcount
        (deactivation race)                never decremented by this ring.

B       Publisher crashes after            Slot refcount inflated;
        treiber_pop or after write_pos     ring entry uncommitted or
        CAS but before sequence store.     slot never published at all.
        (crash leak)
```

**Class A is fully closed** via the `in_flight` quiescence protocol
and full-window drain:

```
~Subscriber():
    1. state = Draining                 — CAS, acq_rel, preserves in_flight;
                                          publishers see non-Live, skip this ring
    2. spin until in_flight == 0        — bounded by commit_timeout
       a) success: quiescence achieved
       b) timeout: publisher likely crashed — skip drain (see below)
    3. if quiesced: drain_unconsumed(ring):
         wp = ring.write_pos            — now guaranteed final
         oldest = max(0, wp - capacity)
         for each entry in [max(oldest, start_pos), wp):
           if the claim word names a slot:
             CAS the claim to "no slot" -- makes this idempotent; a
                                           second pass finds nothing
             slot.refcount--
             if refcount == 0: treiber_push(slot)
           else:
             skip (already drained, or never claimed anything)
    4. state = Free (release)           — ring available for a new subscriber
                                          (timeout path: CAS that preserves
                                          the crashed publisher's in_flight)
```

The key invariant: `in_flight` is incremented by publishers BEFORE
reading `state`, so once `in_flight == 0` after `state = Draining`, no
publisher can be admitted. `write_pos` is truly final.

**Timeout path**: if `in_flight` does not reach 0 within
`commit_timeout`, the destructor does **not** force `in_flight` to 0
and does **not** run `drain_unconsumed()`. Forcing in_flight would
break the quiescence invariant: a slow-but-alive publisher could still
be mid-commit, and drain would race with it, causing double-decrements.
Instead, the destructor skips drain and transitions directly to `Free`.
Leaked slot references are recoverable by the GC paths
(`repair_locked_entries` + `reclaim_orphaned_slots`). A diagnostic
counter `drain_timeouts()` is incremented for observability.

The drain walks `[max(oldest, start_pos), wp)` — not just
`[read_pos, wp)` — because `try_receive()` pins and unpins the slot
(net-zero refcount change), leaving the ring's original reference
(rc=1) on consumed entries. Those entries in `[start_pos, read_pos)`
must also be released. `start_pos` is the `write_pos` captured at
subscriber construction, ensuring a reused ring slot doesn't
double-release entries from a previous subscriber.

Drain keys off the **claim word, not the sequence**: the claim is what
owns a reference, and an entry a repairer turned into a skip marker
still holds one. Keying off `sequence == pos + 1` would strand those.
Clearing the claim as part of the release prevents a future
publisher's eviction from double-decrementing the refcount.

For `try_receive_view()`, a live `SampleView` holds an extra pin
(rc=2: ring ref + view pin). The drain releases the ring ref (rc→1);
`~SampleView()` releases the pin (rc→0) and pushes to free.

### Leak budget

Only Class B can leak slots. Each publisher crash leaks at most
**2 pool slots**:

- The slot the crashed publisher allocated (refcount stuck > 0 because
  the remaining rings were never visited for inline release; or
  refcount 0 and off the free stack, for a crash before the pre-set)

A steal does **not** add to this budget. It leaves the entry's claim
word intact, so the slot it names stays reachable: the next publisher
at that index releases it on the normal take-over path, and a drain
releases it otherwise. This matters beyond the budget -- a steal can
happen without any process crashing (a publisher merely descheduled
past `commit_timeout`), and clearing the claim there would leak a slot
in an otherwise healthy system.

With a typical pool of 256+ slots, the system can tolerate dozens of
crashes before running low. Class B leaks can be recovered by the
garbage collector (see below).


## Garbage Collection

Publisher crash leaks (Class B) leave pool slots with inflated
refcounts -- or, for a crash in the treiber_pop window, refcount 0
while off the free stack. Since the crashed process is gone, no
normal code path will ever return them to the pool. An explicit
garbage collection pass is needed for long-running systems.

### Design principles

- **On-demand only.** The GC must be triggered explicitly by the user
  (after a known crash, on operator command, or from a health-check
  routine). It never runs automatically or periodically, so it never
  interferes with the hot path.
- **Single caller.** Only one thread/process may run GC at a time.
- **Quiesced or fenced.** The simplest approach runs GC while
  publishers and subscribers are paused. A live-traffic variant is
  possible with snapshot fencing but adds complexity.

### Two separate operations

Recovery is split into two methods with different safety profiles:

**`repair_locked_entries()`** — safe under live traffic.

Scans all ring entries. Stale committed entries (>1 wrap behind,
including stale skip markers) are stolen immediately; locked entries
are collected and re-checked after a full `commit_timeout` grace
sleep -- the same position-tagged lock value at both instants proves
its unique holder exceeded the commit budget. Every steal takes
ownership with a CAS to `seq_repair(pos)` before touching the entry,
then commits the entry as a skip marker (`seq_skip(pos)`: tag 01,
word carrying pos + 1). The claim word is left exactly as it was: it
is the only record of which slot the entry still references. A live
publisher that commits first wins the CAS race and the repairer backs
off; a stolen-from publisher that was merely slow records a drop.
Subscribers count a skip-marked position as one lost message: no
payload was ever committed there.

Residuals:
- The victim's late write is refused, whenever it resumes: taking the
  claim over requires replacing metadata from an older position, and
  by then the entry carries its successor's. There is no window in
  which a resumed publisher can reach a newer entry.
- No slot reference leaks. The stolen entry keeps its claim, so the
  next publisher at that index releases it on the normal take-over
  path -- which matters because a steal needs no crash, only a
  publisher descheduled past `commit_timeout`.

```
repair_locked_entries(region):
    candidates = []
    for each ring i in [0, max_subs):
        for pos in [oldest_live, write_pos):
            seq = entries[pos].sequence
            if seq is locked:
                candidates += {entry, pos, seq}        // grace below
            else if seq_pos(seq) + capacity < pos + 1:
                steal(entry, pos, seq)                 // Case B, CAS-guarded
    if candidates: sleep(commit_timeout)               // grace
    for {entry, pos, seq} in candidates:
        if entry.sequence == seq:                      // same holder spanned it
            steal(entry, pos, seq)

steal(entry, pos, observed):                           // entry_steal_and_skip
    CAS entry.sequence: observed -> seq_repair(pos)    // live writer wins: back off
    // entry.meta is deliberately untouched: it is the only record of
    // which slot this entry still references, and the victim cannot
    // damage it (its own write is a guarded compare-exchange).
    entry.sequence    = seq_skip(pos)                  // release: committed, empty
```

**`reclaim_orphaned_slots()`** -- requires full quiescence.

Counts, per slot, the ring entries whose claim names it -- over every
entry of every ring, whatever the sequence word or write_pos says, since
a locked or skip-marked entry still owns the slot its claim names and a
claim can outlive the tenancy that wrote it. It then walks the free
stack to record membership (exact under the quiescence contract, bounded
by `pool_size` against corrupt `next_free` cycles). Every off-stack slot
with no claim is reclaimed regardless of refcount; every off-stack slot
with claims gets its refcount reset to its claim count. Each claim owns
exactly one reference, so under quiescence that count is the correct
refcount: a leaked extra reference would otherwise pin the slot forever,
and a missing one would free it while an entry still names it. The
membership walk is what recovers rc == 0 orphans (a publisher crash
between `treiber_pop` and the refcount pre-set, or a reclaimer killed
between its refcount store and its push) that a refcount-only scan
never could.
NOT safe under live traffic. Requires:
- All publishers quiesced (a publisher between refcount pre-set and
  ring push has rc > 0 but no ring entry yet; one between treiber_pop
  and the pre-set holds an off-stack rc == 0 slot).
- No outstanding `SampleView` objects (a view holds a refcount pin
  without a ring entry reference; reclaiming it would free memory
  still being read).

```
reclaim_orphaned_slots(region):
    claims[0..pool_size) = 0
    for each ring i in [0, max_subs):
        for idx in [0, sub_ring_capacity):
            claim = entries[idx].meta
            if claim names a slot:
                claims[slot named by claim] += 1

    on_stack = {}                            // exact under quiescence
    for idx in chain from free_top, bounded by pool_size:
        on_stack.insert(idx)

    for idx in [0, pool_size):
        if idx in on_stack: continue
        if claims[idx] > 0:
            slot[idx].refcount = claims[idx]
        else:
            slot[idx].refcount = 0
            treiber_push(free_top, slot[idx], idx)
```

### What this recovers

```
Crash scenario                       GC effect
──────────────────────────────────────────────────────────────────────
After treiber_pop, before publish    Slot has refcount 0, not in any
                                     ring, not in the free stack. The
                                     free-stack membership walk proves
                                     it off-stack, and it appears in no
                                     committed entry -> reclaimed.

After refcount pre-set, delivered    Slot is in k rings but refcount
  to k of N rings                    is max_subs. The k ring references
                                     keep it in the `referenced` set,
                                     so GC cannot blindly reclaim it.
                                     However, once those k entries are
                                     eventually evicted or consumed,
                                     refcount drops to (max_subs - k)
                                     and no ring references remain →
                                     next GC pass reclaims it.

After write_pos CAS, before          Entry is overwritten after
  sequence store                     commit_timeout. The crashed slot's
                                     index may be garbage and won't
                                     appear in any committed entry →
                                     reclaimed on next GC pass.
```

### API

```cpp
// Lightweight health check — read-only, safe under live traffic.
// Call periodically from a supervisor to detect crash damage.
// Note: a single nonzero reading may be a transient state (e.g.,
// Draining ring with publishers finishing). Call twice with a gap
// > commit_timeout; persistent counts indicate a real crash.
auto report = region.diagnose();
// report.locked_entries:  entries holding a position-tagged lock, or
//                         committed >1 wrap stale (incl. stale skip markers)
// report.retired_rings:   Free rings with stale in_flight > 0
// report.draining_rings:  Draining rings with in_flight > 0 (usually transient)
// report.dead_rings:      Live/Draining/Reclaiming rings whose owner is gone
// report.live_rings:      active subscriber rings
// report.schema_stuck:    schema slot at Claiming (advisory; may be a live claim)

// Safe under live traffic — commits poisoned ring entries as skip
// markers (CAS steal after a grace re-check; blocks one commit_timeout
// when locked entries exist). Can be called on a health-check timer.
std::size_t repaired = region.repair_locked_entries();

// Reclaims rings whose owning subscriber process has died. Safe under
// live traffic: only provably-dead owners (pid + start time) are touched.
std::size_t dead = region.reclaim_dead_rings();

// Resets retired rings (Free | in_flight>0) so new subscribers can
// claim them. Only safe after confirming the crashed publisher is gone.
// Deliberate post-crash action, not a routine maintenance call.
std::size_t reset = region.reset_retired_rings();

// Requires full quiescence — reclaims orphaned slots.
std::size_t reclaimed = region.reclaim_orphaned_slots();
```

**`diagnose()`** — read-only scan, safe under live traffic. Returns
counts of locked entries and stuck rings. The supervisor calls this
periodically; persistent nonzero counts signal recovery is needed.

**`repair_locked_entries()`** -- commits provably-stale entries as
skip markers. Safe under live traffic: steals are CAS-guarded and
gated on a commit_timeout grace re-check, so a live publisher always
wins and a slow one detects the theft. Can run on a timer.

**`reclaim_dead_rings()`** -- reclaims `Live`/`Draining`/`Reclaiming`
rings whose owning subscriber process has died, identified by the
`owner_pid` + `owner_starttime` recorded on the ring at claim time
and checked against the OS (same liveness test as
`Registry::sweep_stale`). Safe under live traffic and against
concurrent reclaimers: a single-shot CAS moves the ring to
`Reclaiming`, owner death is re-verified under that exclusivity, then
the ring is freed -- or restored, if the check turned out to have
raced a fresh claim (the restore loop only acts while the state is
still `Reclaiming`, so it never stomps the owner's own teardown). A
slow-but-alive subscriber is never touched.
A reclaimer that crashes mid-pass leaves the ring at `Reclaiming`;
that residue is recovered by a later call (owner dead) or by the live
owner's own teardown.
`in_flight` is preserved (a mid-commit publisher must still
`fetch_sub`), so a reclaimed ring with leftover `in_flight` lands in
the retired state for `reset_retired_rings()` to finish.

**`reset_retired_rings()`** — resets stuck rings (`Free | in_flight>0`
→ `Free | in_flight=0`). Only safe after confirming the crashed
publisher is gone. Unlike `repair_locked_entries()`, this is a
deliberate post-crash action. For a dead *subscriber* prefer
`reclaim_dead_rings()`, which is liveness-checked and cannot underflow
`in_flight` against a slow publisher.

**`reclaim_orphaned_slots()`** -- counts ring-entry claims per slot and
walks the free stack for membership, then frees any off-stack slot with
no claim and resets every other off-stack slot's refcount to its claim
count. NOT safe under live traffic -- requires all publishers
quiesced and no outstanding `SampleView` objects.

### Recommended recovery sequence

```
1. diagnose() → persistent nonzero counts (check twice, gap > commit_timeout)
2. repair_locked_entries()          — safe under live traffic
3. reclaim_dead_rings()             — safe under live traffic (dead subscribers)
4. reset_retired_rings()            — after confirming crashed publisher is gone
5. (optional) pause all publishers
6. reclaim_orphaned_slots()         — requires quiescence
7. resume publishers
```

Steps 5–7 are only needed if the pool is exhausted from leaked slots.
In most cases, steps 2–4 restore the channel to full operation.

### Recovery limits and residual windows

The recovery primitives close the common crash classes but have a few
documented edges, all bounded:

- **`reclaim_orphaned_slots()` mid-pass crash is self-healing.** It
  resets a slot's refcount to 0 and pushes it to the free stack as two
  separate stores. If the *recovering* process is killed between them,
  the slot is left rc == 0, unreferenced, and off the stack -- exactly
  the shape the next run's free-stack membership walk reclaims. No
  permanent leak; just re-run the pass.

- **`reset_retired_rings()` trusts the operator.** It zeroes `in_flight`;
  if called while a misclassified slow-but-alive publisher still owes a
  `fetch_sub`, that decrement underflows the packed counter into the state
  bits. It is a post-crash-only action. For a dead *subscriber*,
  `reclaim_dead_rings()` is the liveness-checked alternative and avoids
  this entirely.

- **Claim-window residual (rings and registry).** Liveness recovery keys on
  an owner identity (`owner_pid` for rings, `pid` for registry entries)
  recorded *after* the claiming CAS. A process that crashes in the few
  instructions between winning the CAS and recording its pid leaves the
  slot owned by pid 0 — unattributable, so neither `reclaim_dead_rings()`
  nor `sweep_stale()` reclaims it. The window is a handful of instructions
  and closing it fully would need a separate intent log; in practice the
  slot is lost only on a crash landing in that exact gap, and the pool /
  registry tolerate many such losses before exhaustion.


## ABA Safety

The [ABA problem](https://en.wikipedia.org/wiki/ABA_problem) is the main
pitfall of lock-free CAS loops: between a thread's read and its CAS, other
threads may change a value away and back, making the CAS succeed on stale
state.

Kickmsg avoids ABA by ensuring that **every CAS target is effectively
monotonic** -- it can never return to a previously observed value:

```
CAS site                Why ABA-safe
────────────────────────────────────────────────────────────────────────────
free_top (Treiber)      64-bit tagged pointer: 32-bit generation counter
                        incremented on every push/pop, packed with the
                        32-bit slot index. Same index + different
                        generation = CAS fails.

write_pos (rings)       Monotonically increasing 64-bit counter. Only goes
                        up, never revisits a value.

state (subscriber)      One-way claim cycle: Free -> Live -> Draining ->
                        Free, plus a Reclaiming detour (Live/Draining ->
                        Reclaiming -> Free, or back) that
                        reclaim_dead_rings holds exclusively while
                        re-verifying owner death.
                        Publishers only deliver to Live rings. The
                        packed state_flight design (state + in_flight
                        in a single uint32) eliminates cross-variable
                        ordering concerns: the publisher's CAS atomically
                        verifies state==Live AND increments in_flight in
                        one operation (acq_rel). No Dekker protocol or
                        seq_cst needed.

refcount (pinning)      CAS from rc to rc+1 only when rc > 0. Even if
                        intermediate transitions bring it back to the same
                        value, the invariant ("slot is alive") still
                        holds -- the operation is idempotent on the safety
                        property.
```

The key principle: **make every CAS target monotonic**, either naturally
(counters that only go up) or artificially (generation tag alongside a
recycled value).


## Portability

ABA safety is a property of the **algorithm**, not the CPU. It relies on
the C++ memory model guarantees for `std::atomic`, which are
architecture-independent.

What varies across architectures is the **cost** of atomic operations:

- **x86-64**: strong memory model. `compare_exchange` compiles to a single
  `LOCK CMPXCHG` instruction. `relaxed` loads/stores are free (no extra
  fences emitted).
- **AArch64 (ARMv8)**: weak memory model. `compare_exchange` uses
  `LDXR`/`STXR` (load-exclusive / store-exclusive) pairs. `acquire`/`release`
  orderings emit `LDAR`/`STLR` variants which carry a small cost compared
  to x86, but remain single instructions -- not full memory barriers.
  `relaxed` loads/stores are free on ARM as well.

Additional supported architectures:

- **RISC-V (RV64)**: weak memory model (RVWMO). Lock-free 64-bit atomics
  via `LR`/`SC` pairs. Acquire/release use `fence` instructions.
  Performance characteristics similar to AArch64.
- **MIPS64**: provides 64-bit `LL`/`SC` for lock-free CAS.

**Excluded**: 32-bit platforms (RV32, MIPS32, ARMv7) lack native 64-bit
atomic operations. The library enforces this at compile time via
`static_assert(std::atomic<uint64_t>::is_always_lock_free)`.

All supported architectures provide native 64-bit atomic CAS on aligned
values, so there is no risk of torn reads. The correctness is portable;
only the per-operation latency differs (by a few nanoseconds).

### Platform Abstraction

kickmsg includes its own minimal OS abstraction layer in `os/`, extracted
from the [KickCAT](https://github.com/leducp/KickCAT) project. It follows
the same conventions and organisation: headers in `include/kickmsg/os/`,
platform-specific implementations in `os/<platform>/`.

```
Abstraction      Header                Linux              macOS              Windows
──────────────────────────────────────────────────────────────────────────────────────
SharedMemory     kickmsg/os/           shm_open           shm_open           CreateFileMapping
                 SharedMemory.h        ftruncate/mmap     ftruncate/mmap     MapViewOfFile
Futex            kickmsg/os/           SYS_futex          __ulock_wait       WaitOnAddress
                 Futex.h               FUTEX_WAIT/_WAKE   __ulock_wake       WakeByAddressAll
Time             kickmsg/os/           clock_nanosleep    nanosleep          QueryPerformanceCounter
                 Time.h                clock_gettime      clock_gettime      Sleep
```

**macOS caveat:** `__ulock_wait` / `__ulock_wake` are private Apple APIs.
The ABI has been stable since macOS 10.12 and is used internally by libc++
and libdispatch, but Apple has not published a formal stability guarantee.

On Windows, `SharedMemory::create()` rejects an already existing mapping.
Windows cannot unlink a live mapping as POSIX does; reopening and stamping
it would overwrite live peers' state. Use `try_create()` / `create_or_open()`
when joining an existing mapping is intended.

**Windows limitation.** `WakeByAddressAll` wakes only the calling process.
A blocking `receive()` or Blackboard wait may sleep until timeout when the
writer is in another process. Unread messages can overflow the ring during
that wait. Use a timeout within the ring's buffering budget, or poll.
Cross-process notification requires a different primitive and Windows
multi-process testing.

The core engine (`types.h`, `Region.h`, `Publisher.h`, `Subscriber.h`,
`Node.h`) uses only `std::atomic` and these three abstractions -- no platform
`#ifdef` leaks into the messaging logic.

To add a new platform, implement Time, Futex, and SharedMemory in a new
`os/<platform>/` directory and add the sources to `CMakeLists.txt`.


## Why `futex` instead of `mutex` + `condvar`?

Blocking subscribers to wait for new data could be done with a
`pthread_mutex` + `pthread_cond` pair, but `futex` is a better fit:

- **No shared mutex state in the ring.**  A mutex/condvar requires
  initializing a `pthread_mutex_t` + `pthread_cond_t` in shared memory
  with `PTHREAD_PROCESS_SHARED`, which adds complexity and is fragile
  (a crashed process can leave the mutex locked, causing deadlock).
- **Atomic-native.**  `futex` operates directly on the atomic variable
  the subscriber already checks (`write_pos`). The subscriber does
  `if (write_pos == old) futex_wait(&write_pos, old)`. There is no
  separate lock to acquire.
- **No thundering herd in practice.**  The publisher does
  `futex_wake_all` after writing, but each subscriber reads from its
  own ring -- there is no contention on wakeup.
- **Minimal overhead.**  When data is already available, no syscall
  is issued at all (the subscriber's fast path is a single atomic load).
  The `futex` syscall only triggers when the subscriber must actually
  sleep.


## Channel Patterns

All patterns are conventions on top of the same MPMC pool + rings engine.
The backbone does not enforce these constraints; they are established by
the `Node` API which controls how shared-memory regions are named and
how `channel::Config` defaults are set.

```
PubSub (1-to-N)         Broadcast (N-to-N)         Mailbox (N-to-1)
/{prefix}_{topic}       /{prefix}_broadcast_{ch}    /{prefix}_{owner}_mbx_{tag}
                                                    max_subscribers=1
┌─────┐                 ┌─────┐   ┌─────┐          ┌─────┐   ┌─────┐
│Pub A│                 │Pub A│   │Pub B│          │Pub A│   │Pub B│
└──┬──┘                 └──┬──┘   └──┬──┘          └──┬──┘   └──┬──┘
   │                       │         │                │         │
   ▼                       └────┬────┘                └────┬────┘
┌──────┐                       ▼                           ▼
│ Pool │                   ┌──────┐                    ┌──────┐
└──┬───┘                   │ Pool │                    │ Pool │
   │                       └──┬───┘                    └──┬───┘
   ├──▶ Ring[0] → Sub A       ├──▶ Ring[0] → Sub A        │
   ├──▶ Ring[1] → Sub B       ├──▶ Ring[1] → Sub B        └──▶ Ring[0] → Owner
   └──▶ Ring[2] → Sub C       ├──▶ Ring[2] → Sub A(*)
                               └──▶ Ring[3] → Sub B(*)
                           (*) each node is both pub+sub
```

A fourth pattern, the [Blackboard](#blackboard), is not built on this
engine at all: it is a separate region type with no pool and no rings,
carrying state rather than a stream so that a late reader sees current
values instead of nothing.

### Topic Naming

Topics are global within a prefix namespace. The publisher's node name
is not part of the shared-memory path for PubSub or Broadcast channels
(it is stored as metadata in the header's `creator_name` field).

```
Node API                           SHM name
──────────────────────────────────────────────────────
advertise("lidar", cfg)            /{prefix}_lidar
subscribe("lidar")                 /{prefix}_lidar
join_broadcast("events", cfg)      /{prefix}_broadcast_events
create_mailbox("reply", cfg)       /{prefix}_{node_name}_mbx_reply
open_mailbox("peer", "reply")      /{prefix}_peer_mbx_reply
```

Mailbox paths include the owner's node name because they are personal
reply channels -- the sender must know who to reply to.

Name components are sanitized into POSIX-shm-safe fragments, and that
mapping is many-to-one ("a:b" and "a b" both become "a_b"); the
"broadcast_" / "_mbx_" infixes are not escaped either, and macOS shm
names are truncated hashes.  Two distinct logical channels can
therefore collide onto one shm name.  To detect this, the Node stamps
`identity_hash` into the header at create time — an FNV-1a chain over
a kind tag ("topic" / "broadcast" / "mailbox"), the namespace, and the
RAW (pre-sanitization) logical coordinates.  Opens verify it when both
sides are nonzero and fail with "Identity mismatch on existing region"
instead of silently sharing the region.  Not part of `config_hash`.


## Registry & Discovery

Kickmsg's core IPC path is decentralized: no broker, no daemon, no
central registry.  Channels are plain shared-memory regions that
producers and consumers find by name.  That works well until an
operator asks *"what's running on this box?"* or *"what does this
namespace hold?"* -- which is the job of the **registry**.

### What it is

A single dedicated shared-memory region per namespace, at
`/{namespace}_registry`, holding two fixed-size arrays of `capacity`
rows each: participant entries, then region entries.

```
RegistryHeader (64 B) | ParticipantEntry[capacity] | RegionEntry[capacity]
```

A participant entry records one `(Node, channel, role)` membership and
lives as long as that membership.  A region entry records one region of
the namespace and lives until the region is unlinked (see Region rows).
The rest of this section describes participant entries unless it says
otherwise.
Every field a snapshot reads is atomic -- scalars as `std::atomic<T>`,
names as NUL-padded `std::atomic<uint64_t>` words moved only with
`store_words()` / `load_words()` -- so the seqlock overlap between a
snapshot and a writer reusing the row never involves plain non-atomic
accesses on the same bytes. The generation check discards a copy that
overlapped; it cannot make a plain byte race defined, which is why
version 5 replaced the `char` name arrays:

- `state` — atomic `Free` / `Claiming` / `Active` / `Reclaiming`
- `generation` -- atomic version; even means settled, odd means a writer
  or sweeper holds the row
- `pid` — atomic; OS process id of the owner
- `pid_starttime` — atomic; opaque OS-specific process start time
- `channel_type` — atomic; PubSub / Broadcast
- `role` — atomic; Publisher / Subscriber / Both
- `kind` — atomic; Pubsub / Broadcast / Mailbox (registry-level intent tag)
- `topic_name` -- atomic words; user-facing path (leading `/`, interior `/` preserved)
- `shm_name` -- atomic words; implementation-level POSIX path
- `node_name` -- atomic words; the `Node` that registered
- `created_at_ns` — atomic; registration timestamp

A `Node` lazily opens-or-creates the registry on its first
`advertise` / `subscribe` / `join_broadcast` / `create_mailbox` /
`open_mailbox` call, scans for the first `Free` slot, CAS-claims it
(`Free → Claiming`), writes the fields, then release-stores
`Active`.  The `Node`'s destructor deregisters every slot it claimed.
On its first attach to a region, the `Node` also lists the region with
`add_region`; the destructor leaves that row alone.
`Blackboard::open_or_create` lists its board the same way, with or
without a `Node`, so a board opened directly is still found by a
cleanup.  A registry from another build makes it throw
`VersionMismatch`, as it does a `Node`; any other registry failure
only warns.

### Region rows

Regions outlive their producers by design, so a registry that only knew
participants would forget a region once its last `Node` exited cleanly.
On macOS, where segments cannot be enumerated, the region would then be
unreachable short of guessing its name.  Region rows close that gap:
`Registry::regions()` lists every region of the namespace whether or
not anyone is attached, and `list_topics()` includes idle regions with
empty participant lists.  A namespace cleanup unlinks every
`regions()` name, then `Registry::unlink(namespace)`.

`RegionEntry` holds `state`, `generation`, `channel_type`,
`kind`, `created_at_ns`, `shm_name` and `topic_name`, with the same
atomic-word name storage and the same state machine and seqlock parity
as a participant entry.  It has no owner: no pid, nothing for
`sweep_stale` to reclaim.

- **`add_region`** scans for a settled Active row with the same stored
  name, comparing the name words in place, and returns if one exists.  Otherwise it claims a Free row,
  writes it, publishes Active, then settles the generation.
- **Twin pruning.**  Racing first attaches all miss in the scan and each
  claim a row.  After publishing, each caller issues a seq_cst fence and
  rescans: it keeps the lowest-index row with that name and retires
  every other one, its own included.  Of any two racers, the fences make
  at least one see the other's settled row, and that one retires the
  higher row, so only the lowest survives.  The caller retires its own
  row with the generation it stored, never a reloaded one: a racer may
  already have retired that row and a claimant reused it.  A caller
  killed between
  publishing and pruning can leave a duplicate; `regions()` merges rows
  by name and `remove_region` drops them all.
- **`remove_region`** retires every settled Active row with the name:
  CAS the generation it read even -> odd (fails if the row was retired or
  reused since), store Reclaiming, release fence, settle, then publish
  Free last.  The fence keeps a reader from seeing the settled generation
  with the row still Active; it would then hand a later remover a
  generation that matches the row once Free, and that remover would
  retire a row a claimant may be taking.  Pruning and `sweep_stale` use
  the same retirement (`retire_row`); registration and `add_region` the
  same claim (`claim_row`).
- **Unlink order.**  `Node::unlink_*`, `Blackboard::unlink` and
  `Registry::unlink_region` remove the rows *before* unlinking the
  segment.  On POSIX, an attach racing the unlink can then leave only a
  row naming a missing region, which a cleanup unlinks harmlessly, never
  a live region without a row.  On Windows the unlink is a no-op and a
  segment lives until its last handle closes, so an unlink drops the row
  of a region that may still be mapped; there, handles, not unlinks,
  clean a namespace.  The registry step is best-effort: an unusable
  registry (e.g. a version mismatch) does not stop the segment unlink.
- **Stale rows.**  A row outlives its region when the region is
  unlinked outside the registry (`SharedMemory::unlink`,
  `SharedRegion::unlink`, `rm /dev/shm/...`), or on Windows once its
  last handle closes.  `Registry::remove_region` drops such a row; the
  next creator of that name otherwise finds it already there.  Nothing
  reclaims stale rows automatically: a sweep that drops rows whose
  segment no longer opens would race a creator re-creating it.

A crash mid-add or mid-remove strands the row in Claiming or
Reclaiming, as for participant entries: the slot is lost until the
registry is replaced.

### Seqlock parity

Even generations are settled; odd generations mark a write or recovery hold.
Registration makes the generation odd before writing fields, publishes
`Active`, then settles the generation. Snapshots accept a row only if it is
Active and its generation stays even and unchanged across the copy.

Retirement blocks readers and new registrants before clearing identity:

```
CAS Active -> Reclaiming
set generation odd
clear pid and pid_starttime
settle generation to even
CAS Reclaiming -> Free
```

`Free` is published last so the next registrant cannot overlap these writes.
Sweeps skip Reclaiming and odd generations, even after a crash.

The key property is **cross-platform parity**: Linux `/dev/shm` is
filesystem-visible, but macOS and Windows are not — we can't use
`readdir` to list topics there.  Routing discovery through a regular
`SharedMemory` region means one code path, identical behaviour on
all three targets.

### State machine

```
Registration:
  +------+         +----------+             +--------+
  | Free | --CAS-> | Claiming | --release-> | Active |
  +------+         +----------+             +--------+

Retirement:
  +--------+         +------------+             +------+
  | Active | --CAS-> | Reclaiming | --CAS-----> | Free |
  +--------+         +------------+             +------+

Recovery (dead owner, stable even generation):
  +--------------------+
  | Active or Claiming |
  +--------------------+
            |
            | CAS generation: even -> odd
            v
  +--------------------+
  | Exclusive hold     |
  +--------------------+
            |
            | store state = Reclaiming
            v
  +------------+             +------+
  | Reclaiming | --CAS-----> | Free |
  +------------+             +------+
```

Snapshots acquire-load Active and check for a stable even generation.
Registration's release-store of Active publishes the preceding field writes.

`sweep_stale` validates the dead owner's identity under a settled
generation, then acquires that exact generation with an even-to-odd CAS.
A changed generation makes acquisition fail without modifying the row.
The odd generation excludes other sweepers before `Reclaiming` is
stored. Reclamation clears the identity, settles the generation, and
publishes `Free` last; there is no rollback to `Active`.

### Role upgrade

A `Node` that both advertises and subscribes to the same topic is
recorded as a single entry with `role = Both` rather than two
separate entries.  `Node::touch_registry` detects the existing slot
and upgrades via deregister + re-register.  Upgrades happen at
connect time only — zero hot-path cost.

### Liveness

The registry does not track heartbeats. Diagnostic tools can filter dead
PIDs without changing shared memory. `Registry::sweep_stale()` reclaims dead
owners only when their row has a settled even generation. Registration calls
it when the registry is full.

Rows with PID zero, odd generations, or Reclaiming state are skipped: their
holder may still be writing. A crash in these states can strand a slot until
the registry is replaced.

**PID-reuse mitigation.**  `pid_starttime` is captured at register
time: `/proc/<pid>/stat` on Linux, `sysctl(KERN_PROC_PID)` on Darwin,
`GetProcessTimes()` on Windows.  Sweep compares the stored starttime
against the live process's starttime; a PID-reuse after wraparound
yields a different value and we reclaim.  If the OS returns 0 (the
process is gone by the time we query), the check degrades to
PID-alone.

### Sizing

Default capacity is 4096 rows per table: 4096 x (512 B + 448 B) =
3.75 MiB per namespace.  A robot telemetry Node typically holds a few
hundred topics; the registry is sized for an order of magnitude of
headroom above that.  Exhaustion is non-fatal: `register_participant`
returns `INVALID_SLOT`, `add_region` returns false, and the Node
continues to work without a discovery row -- registration is a
diagnostic nicety, not a correctness dependency.

### Implicit invariants

Registry invariants:

- **Field order is ABI.**  Any field reorder or resize of an entry
  must bump `registry::VERSION`.
  So must a protocol change on an unchanged layout: version 4 kept every
  offset but made the generation parity-based (odd = held), which a
  version-3 writer would violate. Version 5 also kept every offset but
  moves names as atomic words; a version-4 peer's plain `memcpy` would
  race them again. Version 6 appends the `RegionEntry` table; a
  version-5 peer would size the segment without it and never maintain
  region rows. It also widens `shm_name` from 128 to 264 bytes, taken
  from the padding, so every name `compose_shm_name` accepts (256 chars
  on Linux, 260 on Windows) is stored whole and can be unlinked from a
  listing.
- **A version mismatch is fatal.**  Opening a registry stamped with
  another `registry::VERSION` throws `VersionMismatch`; there is no
  migration and no fallback. The shm name is unversioned on purpose, so
  a stale registry left by an older build fails loudly instead of
  splitting discovery. Recovery: stop the old processes, then
  `Registry::unlink(namespace)`.
- **State publication fence.**  `state.store(Active, release)` in
  `register_participant` is the one fence that publishes all field
  writes that preceded it.  `pid` has its own earlier release-store so
  `sweep_stale` can acquire-load it while state is still `Claiming`
  (before the Active fence).  Any new field that needs to be visible
  during `Claiming` must use its own release/acquire pair.
- **Bracket metadata writes with generation changes.** Set an odd generation
  before changing fields and settle it to even after writing them. Publish
  Active before settling; publish Free after settling.
- **Clear identity before reuse.** Zero pid and start time before publishing
  Free, so a new claim cannot be mistaken for its previous owner.
- **Acquire the validated generation.** Read PID and start time under one
  stable even generation, check owner death, then CAS that generation to odd.
  A stale version fails without touching state; an odd version is already held.
- **Leave held rows alone.** Sweeps skip odd generations and Reclaiming rows.
  Their holders may still write metadata, even after clearing PID. A crash
  during such a hold can strand one slot. Recovering it requires a separate
  ownership protocol or confirmed quiescence.
- **`touch_registry` throws only `VersionMismatch`.**  `Node::advertise`
  and friends treat registration as best-effort: any other failure is
  logged once per `Node` (latched via `registry_disabled_`) and
  subsequent calls become no-ops. A version mismatch propagates out of
  `advertise` / `subscribe` / etc., because the namespace mixes builds
  and cannot work. Don't change this contract without also changing
  `Node::advertise`'s error handling.
- **Role upgrade has a brief visibility gap.**  `touch_registry`
  upgrades Publisher/Subscriber → Both via `deregister` + re-register
  (no atomic "change role in place" primitive).  A concurrent
  `snapshot()` may see this Node absent for ~1 µs during the swap.
  Callers treating an empty `list_topics` result as "definitely
  absent" are wrong; the right reading is "absent or in a brief gap."
- **`Kind` and ring state enums are stringified in two places.**  The
  native binding's `__repr__` methods and the Python `_KIND_NAME` /
  ring-state maps in `diagnostics.py` must stay in sync when a new
  enum value is added.
- **`Kind` is an open, forward-compatible enum.**  Adding a value (e.g.
  `Blackboard = 4`) moves no offset and changes no size, so it does
  *not* bump `registry::VERSION` -- which guards `ParticipantEntry`'s
  layout and makes `try_open` throw on mismatch, so bumping it would
  make every running process's registry unreadable machine-wide.
  Readers must therefore tolerate an unknown kind and never switch
  exhaustively without a default.  A blackboard row also carries
  `channel_type = channel::None` (it has no ring geometry) and
  `role = Both`, because producer/consumer is a per-key property there
  and is not known at registration time; `kickmsg bb <name>` surfaces
  the per-key ownership instead.


## Blackboard

### What it is

Everything above is a *stream*: a `Subscriber` attaches at its ring's
current `write_pos` and never sees anything published before it (see
[Subscriber join and visibility window](#subscriber-join-and-visibility-window)).
That is the right model for sensor data, and the wrong one for state.
A node advertising its lifecycle has to heartbeat forever, and a
listener that starts late still waits a full period before it learns
anything.

A **blackboard** is the state counterpart: a shared-memory key-value
store where a writer node declares the keys it owns and a reader node
declares the keys it needs. The writer publishes each key once and
stops; a reader that attaches an hour later reads the current value
immediately, along with how old it is and whether the process that
wrote it is still alive.

It is a separate shared-memory object with its own `MAGIC` and its own
`blackboard::VERSION`, independent of the channel ABI in `types.h`.
Like the registry, it persists beyond any single process.

`blackboard::VERSION` is 2. The layout is unchanged from 1, but the
access protocol is not: payload and key bytes are now accessed as
relaxed atomics (see Read protocol). The race fix only holds
if every peer follows it, and a version-1 peer's plain `memcpy` would
race it again. A mismatch throws `VersionMismatch`, the same fatal
policy as channels and the registry.

### Layout

One region per board at `/{namespace}_bb_{name}`, composed through
`sanitize_shm_component` + `compose_shm_name` like every other shm name,
and stamped with a `Config::identity` fingerprint so the macOS
name-hashing collision described under [Topic Naming](#topic-naming) is
detected at open rather than silently sharing a region.

```
BlackboardHeader     192 B -- magic, version, capacity, max_value_size,
                              total_size, config_hash, identity_hash,
                              creator_pid, created_at_ns
                              | change_seq, waiters   (own cache line)
                              | lock_token            (own cache line)
BlackboardEntry[capacity]  384 B each
                              line 0: state, publish, tenancy, owner_pid,
                                      owner_starttime, key_hash, declared_at_ns
                              then:   key (16 atomic u64 = 128 B), owner_node[64], padding
value cells          capacity * CELLS_PER_KEY cells of value_stride bytes
                              each: BlackboardCell{updated_at_ns, value_len}
                              followed by the payload as atomic u64 words
```

`entries_offset`, `values_offset` and the cell stride are **derived,
never stored**: every field read from the region is a field a hostile
peer can corrupt and that must then be bounds-checked, so the header
carries only what cannot be computed. The stride is
`align_up(sizeof(BlackboardCell) + max_value_size, CACHE_LINE)`, which
makes every cell cache-line aligned and guarantees no two keys share a
line.

The two stored fields, `capacity` and `max_value_size`, are read **once**
at open into a local `blackboard::Geometry` (capacity, value limit,
stride, `values_offset`), and only that copy is validated and kept. The
board and every `Writer` and `Reader` it hands out carry the copy; walks,
`bb_cell_at`, value-size limits and the lock-recovery sweep never
re-read the header, which a peer can rewrite at any time after open.
The creator builds its copy from its own config. This mirrors the
channel's `Geometry` snapshot.

Storing the *configured* `max_value_size` rather than the padded stride
matters twice over. It keeps the alignment slack from being handed out
as extra payload capacity -- a board configured for 128 B must not
accept 176 B, or one peer writes more than a correctly-sized reader can
hold. And it keeps the accepted range identical on the create and open
paths: bounding the derived stride against `MAX_VALUE_SIZE` would let a
board be created at exactly the documented maximum and then fail every
subsequent open.

Defaults are 256 keys and a 1008 B value, about 608 KB per board --
comfortably under the registry's 3.75 MiB per namespace.

### Key state machine

Three states, with the board lock -- not a state value -- providing
exclusion:

```
Free (0) ──► Claiming (1) ──► Active (2)
   ▲                             │
   └──────── sweep_stale ────────┘
      (dead owner; value destroyed)

every transition runs while holding the board lock
```

`Claiming` exists only because it must survive its claimant's death: it
is what tells a recoverer the entry was mid-claim. A takeover or a
release never leaves `Active`.

A key is `Active` whether or not it currently has an owner. Releasing a
key (explicitly, or when the `Writer` handle is destroyed) clears
`owner_pid` and leaves the entry `Active` holding its value: late
readers keep seeing the last state, and a later `declare()` takes it
over. Only `sweep_stale()` returns an entry to `Free`, and doing so
destroys its value -- which is why it is an operator tool and not the
normal restart path.

### Publish protocol: double-buffered value, packed publish word

This is the part worth reading carefully; it is what makes a crashed
writer harmless.

```
publish (atomic<uint64_t>) = (completed_writes << 1) | write_in_progress
live cell                  = (publish >> 1) & (CELLS_PER_KEY - 1)
```

The cell index is a **mask of a counter, never an index stored in shared
memory**, so a corrupt `publish` word cannot address outside the cells.

Writer -- there is exactly one per key, so it caches its own write count
in the handle and uses plain stores rather than RMWs:

```
k = writes_ + 1
publish.store(2*k - 1, relaxed)      // announce write START
atomic_thread_fence(release)         // keeps the odd store above the payload
                                     // stores.  fetch_add(1, release) would NOT:
                                     // a release RMW orders PRIOR ops only.
memcpy(cell[k & 1].payload, data, len)
cell[k & 1].value_len.store(len, relaxed)
cell[k & 1].updated_at_ns.store(monotonic_ns(), relaxed)
atomic_thread_fence(release)
publish.store(2*k, relaxed)          // announce write DONE
```

Announcing at write **start** is load-bearing: cell `k` is clobbered when
write `k + CELLS_PER_KEY` begins, and the odd store is what the reader's
re-check observes. A naive double buffer that bumped its counter only
after the copy would let a reader sit inside the cell being overwritten
while the word looked unchanged.

**A writer that dies mid-`memcpy` leaves `publish` odd at `2k-1`.**
Readers compute `k = publish >> 1` and read the *other* cell, which is
complete, so the last good value stays visible indefinitely. A new owner
resumes the counter and the abandoned bytes are overwritten by its next
write. There is no wedged state, so the blackboard needs **no repair
primitive at all** -- unlike an odd/even seqlock, which would destroy the
crashed node's last state at exactly the moment it is most wanted.

`publish` is 64-bit and is never reset on a same-key takeover: it stays
monotonic for the life of the entry, which preserves the dead owner's
value with no blackout and closes the counter-rewind ABA window. It *is*
reset when a `Free` entry is claimed for a new key -- a `Free` entry never
holds a meaningful value, and without the reset a fresh reader would
resolve the new key and read the previous tenant's bytes.

### Read protocol

```
t1 = tenancy.load(acquire);  if (t1 != cached_tenancy) -> re-resolve
v1 = publish.load(acquire);  k = v1 >> 1;  if (k == 0) -> ENOMSG
len = cell[k & 1].value_len.load(relaxed)
if (len > value_capacity) { len = value_capacity }   // clamp BEFORE the memcpy
memcpy(out, cell[k & 1].payload, len)
atomic_thread_fence(acquire)         // load-bearing: an acquire LOAD orders
                                     // only LATER accesses (cf. read_seqretry's
                                     // smp_rmb).  Same shape as
                                     // Registry::snapshot().
v2 = publish.load(acquire)
retry iff  v2 - (v1 & ~1ULL) >= 2 * CELLS_PER_KEY - 1
```

The unsigned retry predicate is exact for both parities of `v1` and
cannot overflow on a corrupt word. Retries are **bounded**: after
`READ_RETRY_BUDGET` attempts the read reports `EAGAIN` rather than
spinning. `EAGAIN` is transient by construction -- it means a writer
outran the reader, never that anything is broken.

### Errors are standard errno

`Writer::write`, `Writer::release`, `Blackboard::wait` and
`ReadOutcome::ec` are `std::error_code` over `std::errc`: every outcome
the blackboard can report already has a standard errno that names it.

| errno | means |
|---|---|
| `ENOENT` | no entry for this key |
| `ENOMSG` | key declared, never written |
| `EMSGSIZE` | read buffer too small, or written value over `max_value_size` |
| `EAGAIN` | retry budget exhausted under a hot writer; transient |
| `EBADMSG` | typed read: the value is not `sizeof(T)` bytes |
| `EBADF` | default-constructed or moved-from handle |
| `EPERM` | caller is a `fork()` child; the claim is the parent's |
| `ENOTRECOVERABLE` | the entry was swept and re-tenanted -- the claim is gone |
| `EBUSY` | the board lock stayed held for the whole bounded wait |
| `ETIMEDOUT` | `wait()` returned without `change_seq` moving |

Ignoring the result is the caller's choice: no board invariant depends
on it.

The Python bindings map the same outcomes onto Python's own standard:
a failing `write()` or `release()` raises `OSError` with `.errno` set,
and `ReadOutcome` exposes `.errno` to compare against the stdlib `errno`
module. `wait()` stays a `bool` there -- a timeout is an ordinary answer,
not a failure.

**Values are always copied.** There is deliberately no zero-copy view: a
writer may overwrite the cell mid-read, so unlike `SampleView`'s
refcount-pinned slot there is nothing safe to point at. Pinning would
reintroduce the failure mode this design exists to remove -- a crashed
reader blocking a writer.

In the overtake window a reader's copy really does overlap a writer's.
Discarding the copy afterwards is not enough in the C++ model: plain
overlapping accesses are a data race, undefined behavior even if the
result is thrown away. So a payload is stored as an array of
`std::atomic<uint64_t>` words following its `BlackboardCell`
(`bb_cell_words()`), and both sides move it only as **whole relaxed
words** (`store_words()` / `load_words()`). The writer zero-pads a
partial last word. The cell always has room for it, because the stride
rounds `sizeof(BlackboardCell) + max_value_size` up to a cache line.
The reader copies only `len` bytes out of its last word. Every
concurrent access to a payload word is therefore an atomic access of
the same object type and size. Plain `memcpy` would race, byte atomics
mixed with word atomics would be undefined, and `atomic_ref` over byte
storage would not name a real `uint64_t` object. Being plain
`std::atomic`, this needs no toolchain-specific code.

Ordering is unchanged, and this is what makes it sound. The writer does:
odd `publish` store, release fence, relaxed payload stores, release fence,
even `publish` store. The reader does: acquire load of `publish`, relaxed
payload loads, acquire fence, reload of `publish`. If any payload load
observes a store from an overtaking write, the reader's acquire fence
synchronizes with that write's first release fence. Its later reload of
`publish` then sees at least that write's odd value, and the overtake
check discards the copy. ThreadSanitizer confirms the accesses are
race-free, with no suppressions left. It does not model
`atomic_thread_fence`, so the ordering argument above is what covers the
fences. The blackboard stress scenario asserts that no torn value ever
escapes, over hundreds of thousands of reads.

The price is copy bandwidth, because relaxed atomics do not vectorize:
on x86-64, a 1008 B read went from about 13 ns to 33 ns, and 1 MiB
values copy about 1.8x slower. Values of a few words are unaffected. A
true atomic `memcpy` (WG21 P1478) would remove that cost, but it is not
available in C++20.

### Listing the board

`Reader` answers "what is under this key". Three calls answer "what keys
are there": `snapshot()`, `keys()` and `read_all()`.

`snapshot()` is the diagnostic one. It reports ownership -- `owner_pid`,
`owner_node`, `owner_alive` -- and pays for it twice: it takes the board
lock, because a takeover rewrites `owner_node` in place with no seqlock
over those bytes, and it probes liveness with one OS call per active key
once the lock is dropped.

`keys()` and `read_all()` walk the entry array **unlocked**, running the
read protocol above over each `Active` entry: `keys()` copies the key,
`read_all()` copies the key and the value. A key overtaken by its writer
mid-read is dropped rather than returned torn. `keys()` lists a
declared-but-never-written key; `read_all()` has no value to return for
one.

The unlocked walk copies key bytes that `claim_free_slot()` may be
rewriting under the board lock, and so does `Reader::resolve()`'s key
compare. Keys are stored the same way as payloads: `BlackboardEntry::key`
is `std::atomic<uint64_t>[KEY_MAX / 8]`, with the same offset and size as
the old `char[KEY_MAX]`. `bb_store_key()` writes the zero-padded
`KEY_MAX` bytes as whole words, and `bb_load_key()` / `key_equals()`
take a whole-word copy before comparing it or returning it. The tenancy
re-check after the copy discards a torn key. `owner_node` stays plain bytes: it is only written and read
under the board lock.

Neither call is atomic across the board: a key claimed or written during
the walk may or may not appear. `change_seq()` tells a caller whether the
board moved under it -- read it first, list, then compare.

### Key claim and uniqueness

`declare()` first scans for an `Active` entry holding the key (takeover),
then claims the first `Free` entry. The second path needs care: two
processes can both miss a not-yet-existing key and then claim two
*different* free entries for it, which would break the one-owner-per-key
invariant.

The resolution is index-ordered. A claimant writes the key bytes, then
release-stores `key_hash` last -- so `key_hash != 0` means "this claim's
key is knowable", and a `Free` entry always reads `key_hash == 0`
(`sweep_stale` clears it, the one field it does clear). The claimant then
scans every *lower* index:

- a lower index holding this key -> back out to `Free` and retry;
- a lower index `Claiming` with `key_hash == 0` -> its key is not yet
  knowable, so wait and re-scan;
- otherwise -> finalize to `Active`.

Only lower indices are ever waited on, which makes the wait graph a DAG:
index 0 never waits, so someone always makes progress.

A claimant killed mid-claim is handled, not merely tolerated. Owner
identity (`owner_starttime`, then a release-store of `owner_pid`) is
published **first**, immediately after the `Free -> Claiming` CAS and
before the key bytes -- so an abandoned claim stays attributable and
`sweep_stale()` reclaims it. Without that ordering, an abandoned claim
that had already published `key_hash` would make its key undeclarable
forever, since every later claimant would read it as a permanent
conflict. `declare()` therefore sweeps and retries once before giving
up, mirroring `Registry::register_participant`'s sweep-and-retry on a
full registry.

An exhausted wait is **not** permission to proceed. `CLAIM_SETTLE_SPINS`
bounds how long a claimant waits on a lower-index key that has not been
published, but on timeout it backs out and retries rather than going
`Active`: a claimant that was merely slow will publish the same key
afterwards, and treating the timeout as success would leave two entries
owning one key. Refusing is the correct trade -- the claim is
unavailable, not wrong.

One residual window remains, and it is the registry's: a process killed
between a state CAS and its identity store leaves an entry nothing can
attribute. `sweep_stale()` deliberately skips those -- they are
indistinguishable from a live transition still in progress -- so such an
entry leaks until the region is unlinked, and blocks its key. The window
is two stores wide.

### Change notification

One board-wide `change_seq` counter plus a `waiters` count, on their own
cache line so the read-mostly header line is never dirtied by a commit.
Every value update, key claim and key release bumps `change_seq`, then
runs the same Dekker conditional-wake pair as the publish path
(`seq_cst` fence, then wake only if someone is parked).

`change_seq` is the futex word directly: `futex_wait` takes an
`atomic<uint64_t>` and watches its low 32 bits, exactly as
`SubRingHeader::write_pos` does. A lost wakeup therefore needs 2^32
updates inside one park window -- the same property `write_pos` has, and
the reason **every wait takes a finite caller-supplied timeout**. There
is no infinite-wait API.

`waiters` is a **counter, not a flag**. `SubRingHeader::has_waiter` can
be a flag because each ring has exactly one owner; a board has N readers
on one word, and with a flag reader A's `store(0)` would erase reader B's
registration and B would sleep to its timeout. A reader killed while
parked leaves the count high, which degrades toward *more* wakeups, never
fewer.

One counter, not a queue per key: a woken reader re-checks only the
cached `(publish, tenancy)` of its own declared keys -- a handful of
relaxed loads on lines it already owns -- so a spurious wake is cheap.
At the pattern this is built for (a few keys at a few Hz, many readers)
the wake traffic is negligible. It degrades above roughly 1 kHz aggregate
updates with tens of parked readers; that is what pub/sub is for.

### Ownership, liveness, and the recovery contract

Ownership is exclusive: `declare()` on a key owned by a live process
throws. It succeeds when the key is free, when it is unowned, or when its
owner is **provably** dead -- `owner_is_dead()` in `os/Process.h`, the
same pid + start-time check `Registry::sweep_stale` and the ring reclaim
use, so a slow-but-alive writer is never evicted.

"Provably dead" includes a process that has exited but has not been
reaped. A zombie answers `kill(pid, 0)` and still reports the start time
it was recorded with, so pid + start time alone calls it alive forever --
and nothing would ever reclaim from a corpse whose parent never waits.
`process_probe()` reports that state (`/proc/<pid>/stat` field 3 on
Linux, `SZOMB` on Darwin, a zero-timeout wait on Windows) and
`owner_is_dead()` treats it as dead. The board lock uses the same rule:
an unreaped holder would otherwise wedge every board operation forever.

Ownership is also **per process, not per handle**. A `Writer` inherited
across `fork()` records the declaring pid, and in a child both `write()`
and `release()` are no-ops: otherwise the child could publish under the
parent's key, and the child's `~Writer` -- which runs on every exit path
-- would hand the parent's claim away behind its back.

Following the recovery contract used everywhere else in this document:

- `snapshot()` and every read are **safe under live traffic**.
  `snapshot()` probes owner liveness, which costs one OS call per active
  key, so it belongs on a health timer or in the CLI -- never on a read
  path.  Those probes run **after** the board lock is dropped: a /proc
  read per key across a full board is long enough for a concurrent
  `declare()` to burn its yield budget and report a busy board.
- `sweep_stale()` is also **safe under live traffic**: it takes the board
  lock and re-verifies death under it, so a slow-but-alive writer is
  never touched. It is nonetheless destructive -- it frees keys whose
  owner is gone, discarding their last values. The normal crash-restart
  path is `declare()`'s takeover, which preserves them.
- An unowned key -- released on purpose -- is never swept. `owner_pid ==
  0` on an `Active` entry is a deliberate state, not crash residue.

Releasing a key takes the board lock like every other transition.
Clearing ownership without it is a real hazard rather than a theoretical
one:
`owner_pid = 0` makes the entry takeable, so a concurrent `declare()` can
complete a takeover between that store and the ones after it -- and those
would then wipe the new owner's start time and bump `tenancy` past the
handle it was just given, leaving a writer that can never write again.

Exclusion is a **board-level recoverable mutex**, `BlackboardHeader::
lock_token`, and every metadata operation runs under it: `declare`,
`release`, `sweep_stale` and `snapshot`. The value paths -- `write` and
`read` -- never touch it and stay lock-free.

The lock is board-wide rather than per-entry because the invariant it
protects is board-wide. "No two entries hold the same key" spans the
whole array, and no per-entry lock can enforce it: two claimants working
on different entries exclude nothing between them. Both can scan, both
can see nothing, and both can commit. Earlier designs tried to
approximate a global lock with a downward scan and a back-off protocol;
that scan is inherently asymmetric -- a claimant at a lower index never
sees one already committed above it -- so duplicates survived. Scanning
for the key and claiming a slot must be one indivisible step, which is
what the board lock makes them.

`declare` is a connect-time operation and `snapshot` a diagnostic one, so
serializing them costs nothing that matters. What it buys is that pass 1
finding no entry for a key is a *proof* rather than a snapshot.

### The lock token

The token packs the holder's pid with a fingerprint of its start time
into one word: `(fingerprint : 32 | pid : 32)`, zero meaning unlocked.

Packing is not tidiness, it is the correctness argument. Read as two
separate fields, a transfer briefly exposes the new holder's pid beside
the old holder's start time -- and a third party reading that pair
concludes a live holder is dead and steals the lock. One word, one CAS,
no window. pid fits in 32 bits on every supported platform (Linux
`pid_max` is 2^22; Darwin and Windows ids are 32-bit). A fingerprint
collision costs a missed reclaim, never a false one, because the pid must
match too.

An abandoned lock transfers **directly** from the dead holder's token to
the recoverer's, never passing through zero, so no third party can slip
in while the board is being repaired.

One consequence worth stating because it is easy to get wrong: every
thread in a process computes the *same* token, so the lock must not treat
"held by my own token" as re-entry. Doing so makes it unusable between
threads of one process -- a release gives up instantly and strands
ownership on a live owner, which no sweep can reclaim. Nothing nests
(`declare` and `sweep_stale` both call the already-locked sweep body), so
a thread that finds its own process's token simply waits.

### One way to hold it

`BoardGuard` is the only way to take the lock, and it is `[[nodiscard]]`.
That shape is not decoration: every lock defect found in review was the
same mistake in a different place -- a fallible acquisition whose result
was ignored, or a manual unlock skipped by an early exit. `snapshot()`
managed both, reading unlocked when its budget expired and leaking the
lock if building a row threw. The guard makes each a compile error or an
unavoidable branch rather than something to re-check by eye.

A leaked lock is worse than it sounds, because the lock outlives the
process that dropped it. Leaking it and *dying* is harmless -- the token
names a dead pid and the next actor transfers it. Leaking it while
*surviving* is not: the token names a live pid, is never transferred, and
every operation on that board in every process blocks forever. That
asymmetry is why the guard exists rather than a convention.

Teardown waits, but not forever. `Writer::release()` cannot report
failure -- it runs from a destructor -- and giving up leaves ownership
recorded for a process that is still alive, which no sweep can reclaim
until that process exits. So it waits, and every critical section is a
bounded, non-blocking scan with a dead holder's lock transferred, which
is what makes the wait terminate. The bound is nevertheless wall clock
(`RELEASE_LOCK_WAIT`, two seconds) and not a yield count: only wall clock
bounds how long a destructor can stall, and a destructor that can hang
the process on a wedged peer is not a shape worth keeping.
`declare()`, `snapshot()` and `sweep_stale()` use a yield budget and
report busy, so a caller that would rather fail than block can.

One trap worth recording: every thread in a process computes the same
token, so the lock must not treat "held by my own token" as re-entry.
Doing so makes it unusable between threads of one process. Nothing nests,
so a thread that meets its own process's token simply waits.

### The lock excludes metadata, not writers

`snapshot()` holds the board lock, but the value path is lock-free by
design and keeps running underneath it. So a snapshot's value tuple needs
the same `publish` re-check a read performs: without it, two writes can
wrap back onto the cell the snapshot chose and pair `update_count` k with
the length and timestamp of k+2.

### Recovery is total

Whoever inherits an abandoned lock repairs the board before doing
anything else, and the repair is defined over *every* entry state rather
than the ones a particular path happens to produce:

- `Claiming` -> `Free`. A claim that never committed never handed out a
  `Writer`, so it owns nothing. Promoting it to `Active` would invent an
  owner that never existed and could duplicate a key another entry
  legitimately holds.
- `Active` with no `key_hash` -> `Free`. This is a death partway through
  freeing an entry, which clears identity before publishing `Free`. Left
  alone it is a phantom: it matches no reader, has no owner to sweep, and
  holds a slot forever.
- `Free` carrying identity -> identity cleared. The mirror case. A free
  entry that kept a dead pid would be inherited by the next claimant, and
  a sweeper would then reclaim that live claim using the corpse's pid.
- `Active` with a key -> kept. Whatever ownership it carries is the
  normal sweep's business.

A board opened through `Node` carries the node's own name, so `declare()`
labels every key with it and callers never repeat it. A standalone board
takes the name at open time, mirroring `SharedRegion::create`'s
`creator_name`.

`Claiming` exists only to survive its claimant's death; it is what tells
a recoverer the entry was mid-claim. A takeover or a release never leaves
`Active` at all, which is why there is no `Reclaiming` state.

### Verifying it

Reasoning about this by inspection failed repeatedly, each fix seeding
the next defect, so the invariants are tested rather than argued.

`tests/unit/blackboard-t.cc` carries a **crash-point matrix**: every
store in every transition, fabricated as a death at that point would
leave it, with the board lock marked as held by that dead process, then
swept and checked against one postcondition -- terminal state, lock free
again, no phantom `Active`, no identity on a `Free` entry, board still
declarable, neighbours untouched. It also covers forged states no live
actor can produce, because a corrupt peer can write them and each would
otherwise wedge a key or leak a slot.

The matrix models one actor dying. The cross-entry invariant needs two
live actors, so a separate test runs many threads declaring a few keys
repeatedly and asserts no key is ever held by two entries or granted to
two writers. Run against a build without the board lock it reports up to
three simultaneous owners of one key -- which is the defect it exists to
catch.

### Mechanism, not policy

The library never interprets a value's bytes, never defines a staleness
threshold, and never re-declares a key on a writer's behalf. It exposes
`updated_at_ns` (from `monotonic_ns()`, which is host-wide on all three
platforms, so cross-process age arithmetic is valid and does not jump on
an NTP step), the owner pid, and a change counter. What counts as "too
old" is the caller's.

One deliberate exception to the schema section's "the library does no
waiting on behalf of the user": `wait()` blocks. A futex on a counter is
a mechanism -- it replaces a polling loop the caller would otherwise
write worse. A retry loop with a staleness threshold would be policy, and
is left out.

### Sizing

```
region = 192
       + capacity * 384                              (entries)
       + capacity * CELLS_PER_KEY * value_stride     (values)
```

At the defaults (`capacity = 256`, `max_value_size = 1008`,
`CELLS_PER_KEY = 2`, so `value_stride = 1024`): 192 + 98304 + 524288 =
622784 B, about 608 KB.
`capacity` and `max_value_size` are create-time parameters that openers
inherit and are checked against via `config_hash`, exactly like channel
geometry.


## Design Tradeoffs

### Silent data loss on slow subscribers

When a subscriber's ring overflows, the publisher silently evicts the
oldest entry to make room. The subscriber only discovers lost messages
after the fact, via the `lost()` counter. This is an intentional design
choice:

- **Non-blocking guarantee.** A fast publisher is never stalled by a slow
  subscriber. This is critical for real-time data where the latest value
  matters more than completeness.
- **Per-subscriber isolation.** Overflow in one ring does not affect other
  subscribers (each ring is independent).
- **No backpressure.** There is no mechanism for a subscriber to signal
  the publisher to slow down. If you need reliable delivery, implement
  acknowledgement and flow control in the upper layer.

The `lost()` counter lets the application detect overflow and act on it
(e.g., log a warning, skip to the latest sample, or resize the ring).

### Pool exhaustion

When the slot pool is empty, `allocate()` returns an `AllocatedSlot`
whose `valid()` is false, and `send()` returns `-EAGAIN`. If the payload exceeds `max_payload_size`,
`send()` returns `-EMSGSIZE`. On success, `send()` returns the number
of bytes written. The publisher must handle errors — typically by
yielding and retrying on `-EAGAIN`, or failing on `-EMSGSIZE`.
No exception is thrown and no slot is leaked.

This happens when all pool slots are in-flight (allocated, published,
but not yet consumed and released by all subscribers). Increasing
`pool_size` or reducing the number of active subscribers alleviates it.

### CAS-lock contention

During the two-phase commit, the publisher CAS-locks the ring entry
before writing data. If another publisher holds the lock, the current
publisher retries up to 64 times. If all retries fail, delivery to
that subscriber ring is silently abandoned — the message is lost for
that subscriber only. The excess refcount adjustment handles the
slot lifecycle correctly.

This only occurs under very high MPMC contention (many publishers
competing for the same ring entry). In practice, the lock is held
for two relaxed stores + one release store (~nanoseconds), so the
64-retry budget is generous.

### Slot leak window on publisher crash (Class B)

If a publisher crashes between `treiber_pop` (slot allocated, refcount=0)
and `refcount.store(max_subs)`, the slot has refcount=0 and is neither
in the free stack nor referenced by any ring entry. No normal code
path will ever touch it again -- but it is not lost:
`reclaim_orphaned_slots()` walks the free stack for membership and
reclaims any slot that is neither referenced nor on the stack,
regardless of refcount. A fresh `SharedRegion::create` (full
reinitialization) also recovers it.

This is a bounded leak between GC passes: at most one slot per
publisher crash in that specific window (a few instructions wide).

**Operational guidance:** if your deployment involves frequent publisher
crashes (e.g. during development, or in a watchdog-restart architecture),
size the pool with enough headroom to absorb the expected number of
orphans between `reclaim_orphaned_slots()` passes or region
recreations. For a pool of 256 slots and a crash rate of one per
hour, the leak is negligible.

### Pool and Ring Sizing

The `pool_size` and `sub_ring_capacity` parameters interact:

- **`sub_ring_capacity`** is the per-subscriber jitter absorption buffer.
  When a subscriber is descheduled, its ring fills up. Once full, new
  messages are dropped for that subscriber regardless of free pool slots.
  At a publish rate of R Hz, a ring of capacity C gives C/R seconds of
  tolerance before loss.

- **`pool_size`** must be **more than** `sub_ring_capacity * max_subscribers`.
  Each active subscriber can hold up to `sub_ring_capacity` slot
  references (its entire ring window). Pool slots are only freed when
  **all** subscribers have consumed or evicted them (refcount reaches 0).
  With M slow subscribers each holding a full ring window, the pool
  needs M * C slots to avoid starvation. If the pool is too small,
  the publisher exhausts it and `allocate()` fails even when individual
  subscribers have room.

  Allocation happens before ring eviction. If every slot is held by a ring,
  the next allocation fails and cannot trigger eviction. Receiving does not
  help: the ring keeps its reference until overwrite or teardown. For one
  subscriber with capacity 4 and a pool of 4, four sends exhaust the pool
  even if every message was received.

**Sizing rule:** `pool_size > sub_ring_capacity * max_subscribers`
(hard minimum: at least one slot must stay allocatable so eviction can
start). In practice, add 2x headroom for bursty traffic:
`pool_size = sub_ring_capacity * max_subscribers * 2`.

The `sub_ring_capacity` is the primary tuning knob:

```
Publish rate    Ring capacity    Tolerance before loss
──────────────────────────────────────────────────────
  1 kHz            64              64 ms
  1 kHz           256             256 ms
 10 kHz            64             6.4 ms
 10 kHz           256              26 ms
100 kHz            64             640 us
100 kHz           256             2.6 ms
```

At 1 kHz (typical control loop), even the default ring capacity of 64
provides 64 ms of scheduling tolerance -- well beyond typical OS jitter
(< 10 ms). Under heavy system stress with `stress-ng`, a ring of 256
recovers ~70% of messages vs ~35% with ring=64 (10 subscribers, burst
publish at full rate).

### Zero-copy pin CAS bound

In `try_receive_view()`, the subscriber CAS-pins a slot by incrementing
its refcount from `rc` to `rc + 1` (retrying while `rc > 0`). Under
contention from M concurrent subscribers pinning the same hot slot,
each CAS may fail and retry. However, the retry count is bounded by M:
every successful CAS by another subscriber represents forward progress,
so this loop cannot livelock.
