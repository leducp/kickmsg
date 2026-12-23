"""Kickmsg — lock-free shared-memory IPC"""

import datetime
import enum

from . import hash as hash, schema as schema


class ChannelType(enum.Enum):
    NoChannel = 0

    PubSub = 1

    Broadcast = 2

class Config:
    def __init__(self) -> None: ...

    @property
    def max_subscribers(self) -> int: ...

    @max_subscribers.setter
    def max_subscribers(self, arg: int, /) -> None: ...

    @property
    def sub_ring_capacity(self) -> int: ...

    @sub_ring_capacity.setter
    def sub_ring_capacity(self, arg: int, /) -> None: ...

    @property
    def pool_size(self) -> int: ...

    @pool_size.setter
    def pool_size(self, arg: int, /) -> None: ...

    @property
    def max_payload_size(self) -> int: ...

    @max_payload_size.setter
    def max_payload_size(self, arg: int, /) -> None: ...

    @property
    def commit_timeout(self) -> datetime.timedelta:
        """Commit timeout as a timedelta (microsecond resolution)."""

    @commit_timeout.setter
    def commit_timeout(self, arg: datetime.timedelta | float, /) -> None: ...

    @property
    def schema(self) -> SchemaInfo | None: ...

    @schema.setter
    def schema(self, arg: SchemaInfo | None) -> None: ...

    @property
    def schema_capacity(self) -> int:
        """Bytes reserved for the schema blob. Part of the config hash."""

    @schema_capacity.setter
    def schema_capacity(self, arg: int, /) -> None: ...

    @property
    def schema_blob(self) -> bytes:
        """Schema blob baked with `schema` at create time. Ignored on open."""

    @schema_blob.setter
    def schema_blob(self, arg: bytes, /) -> None: ...

    def __repr__(self) -> str: ...

class SchemaInfo:
    def __init__(self) -> None: ...

    @property
    def identity(self) -> bytes: ...

    @identity.setter
    def identity(self, arg: bytes, /) -> None: ...

    @property
    def layout(self) -> bytes: ...

    @layout.setter
    def layout(self, arg: bytes, /) -> None: ...

    @property
    def name(self) -> str: ...

    @name.setter
    def name(self, arg: str, /) -> None: ...

    @property
    def version(self) -> int: ...

    @version.setter
    def version(self, arg: int, /) -> None: ...

    @property
    def identity_algo(self) -> int: ...

    @identity_algo.setter
    def identity_algo(self, arg: int, /) -> None: ...

    @property
    def layout_algo(self) -> int: ...

    @layout_algo.setter
    def layout_algo(self, arg: int, /) -> None: ...

    @property
    def flags(self) -> int: ...

    @flags.setter
    def flags(self, arg: int, /) -> None: ...

    @property
    def blob_hash(self) -> bytes: ...

    @blob_hash.setter
    def blob_hash(self, arg: bytes, /) -> None: ...

    @property
    def blob_algo(self) -> int: ...

    @blob_algo.setter
    def blob_algo(self, arg: int, /) -> None: ...

    @property
    def blob_size(self) -> int:
        """Set by the library from the claimed blob; any value written here is ignored."""

    def __repr__(self) -> str: ...

class HealthReport:
    @property
    def locked_entries(self) -> int: ...

    @property
    def retired_rings(self) -> int: ...

    @property
    def draining_rings(self) -> int: ...

    @property
    def dead_rings(self) -> int: ...

    @property
    def live_rings(self) -> int: ...

    @property
    def schema_stuck(self) -> bool: ...

    def __repr__(self) -> str: ...

class RingStats:
    @property
    def state(self) -> int:
        """Ring state as raw int: 0=Free, 1=Live, 2=Draining."""

    @property
    def in_flight(self) -> int: ...

    @property
    def write_pos(self) -> int: ...

    @property
    def dropped_count(self) -> int: ...

    @property
    def lost_count(self) -> int: ...

    def __repr__(self) -> str: ...

class RegionStats:
    @property
    def rings(self) -> list[RingStats]: ...

    @property
    def total_writes(self) -> int: ...

    @property
    def total_drops(self) -> int: ...

    @property
    def total_losses(self) -> int: ...

    @property
    def live_rings(self) -> int: ...

    @property
    def pool_free(self) -> int: ...

    @property
    def pool_size(self) -> int: ...

    def __repr__(self) -> str: ...

class RegionInfo:
    @property
    def shm_name(self) -> str: ...
    @property
    def channel_type(self) -> ChannelType: ...
    @property
    def version(self) -> int: ...
    @property
    def config_hash(self) -> int: ...
    @property
    def total_size(self) -> int: ...
    @property
    def max_subs(self) -> int: ...
    @property
    def sub_ring_capacity(self) -> int: ...
    @property
    def pool_size(self) -> int: ...
    @property
    def max_payload_size(self) -> int: ...
    @property
    def commit_timeout_us(self) -> int: ...
    @property
    def schema_capacity(self) -> int: ...
    @property
    def creator_pid(self) -> int: ...
    @property
    def creator_name(self) -> str: ...
    @property
    def created_at_ns(self) -> int: ...

    def __repr__(self) -> str: ...

class SharedRegion:
    @staticmethod
    def create(name: str, type: ChannelType, cfg: Config, creator: str = '') -> SharedRegion: ...

    @staticmethod
    def open(name: str) -> SharedRegion: ...

    @staticmethod
    def create_or_open(name: str, type: ChannelType, cfg: Config, creator: str = '') -> SharedRegion: ...

    @property
    def name(self) -> str: ...

    @property
    def channel_type(self) -> ChannelType: ...

    def schema(self) -> SchemaInfo | None: ...

    def schema_blob(self) -> bytes:
        """Published schema blob; empty while unset, claiming, or absent."""

    def try_claim_schema(self, info: SchemaInfo, blob: bytes = b'') -> bool: ...

    def reset_schema_claim(self) -> bool: ...

    def diagnose(self) -> HealthReport: ...

    def stats(self) -> RegionStats:
        """Runtime counter snapshot (per-ring + aggregate). Safe under live traffic."""

    def info(self) -> RegionInfo:
        """Static header metadata: geometry, creator, version."""

    def repair_locked_entries(self) -> int: ...

    def reset_retired_rings(self) -> int: ...

    def reclaim_dead_rings(self) -> int:
        """
        Free rings whose subscriber process is gone. Safe under live traffic. Returns the number reclaimed.
        """

    def reclaim_orphaned_slots(self) -> int: ...

    def unlink(self) -> None: ...

    def __repr__(self) -> str: ...

def unlink_shm(name: str) -> None:
    """Unlink a shared-memory entry by name (no-op if absent)."""

class Role(enum.Enum):
    Publisher = 1

    Subscriber = 2

    Both = 3

class Kind(enum.Enum):
    Pubsub = 1

    Broadcast = 2

    Mailbox = 3

    Blackboard = 4

class Participant:
    @property
    def pid(self) -> int: ...

    @property
    def pid_starttime(self) -> int: ...

    @property
    def created_at_ns(self) -> int: ...

    @property
    def channel_type(self) -> int: ...

    @property
    def role(self) -> int: ...

    @property
    def kind(self) -> int: ...

    @property
    def shm_name(self) -> str: ...

    @property
    def topic_name(self) -> str: ...

    @property
    def node_name(self) -> str: ...

    def __repr__(self) -> str: ...

class RegionRecord:
    @property
    def created_at_ns(self) -> int: ...

    @property
    def channel_type(self) -> int: ...

    @property
    def kind(self) -> int: ...

    @property
    def shm_name(self) -> str: ...

    @property
    def topic_name(self) -> str: ...

    def __repr__(self) -> str: ...

class TopicSummary:
    @property
    def shm_name(self) -> str: ...

    @property
    def topic_name(self) -> str: ...

    @property
    def channel_type(self) -> int: ...

    @property
    def kind(self) -> int: ...

    @property
    def created_at_ns(self) -> int: ...

    @property
    def producers(self) -> list[Participant]: ...

    @property
    def consumers(self) -> list[Participant]: ...

    @property
    def stall_producers(self) -> list[Participant]: ...

    @property
    def stall_consumers(self) -> list[Participant]: ...

    def __repr__(self) -> str: ...

class Registry:
    @staticmethod
    def open_or_create(namespace: str, capacity: int = ...) -> Registry:
        """Open the registry SHM for `namespace`, creating it if absent."""

    @staticmethod
    def try_open(namespace: str) -> Registry | None:
        """Open an existing registry; returns None if none exists."""

    @staticmethod
    def unlink(namespace: str) -> None:
        """Remove the registry SHM for `namespace` from the filesystem."""

    def snapshot(self) -> list[Participant]:
        """Copy all currently Active participant entries. Does not filter by process liveness."""

    def remove_region(self, shm_name: str) -> None:
        """Drop every row listing `shm_name`. Call it before unlinking the region."""

    def regions(self) -> list[RegionRecord]:
        """Listed regions, one per shm_name, sorted by shm_name. A region stays listed until it is unlinked, even once every participant has left."""

    def list_topics(self) -> list[TopicSummary]:
        """Topic-centric view: groups listed regions and participants by shm_name and splits participants into producer/consumer x alive/stall lanes."""

    def sweep_stale(self) -> int:
        """Reclaim slots owned by processes that no longer exist. Returns the number of slots freed."""

    @property
    def name(self) -> str: ...

    @property
    def capacity(self) -> int: ...

    def __repr__(self) -> str: ...

class SampleView:
    def __buffer__(self, flags, /):
        """
        Return a buffer object that exposes the underlying memory of the object.
        """

    def __release_buffer__(self, buffer, /):
        """
        Release the buffer object that exposes the underlying memory of the object.
        """

    def __len__(self) -> int: ...

    @property
    def ring_pos(self) -> int: ...

    @property
    def valid(self) -> bool: ...

    def release(self) -> None:
        """
        Release the slot pin early.  Idempotent; after this, any NEW memoryview(view) call raises BufferError.  Memoryviews obtained before .release() remain valid as pointers but should not be used (the pin is gone).
        """

    def __enter__(self) -> SampleView: ...

    def __exit__(self, *args) -> None: ...

    def __repr__(self) -> str: ...

class AllocatedSlot:
    def __buffer__(self, flags, /):
        """
        Return a buffer object that exposes the underlying memory of the object.
        """

    def __release_buffer__(self, buffer, /):
        """
        Release the buffer object that exposes the underlying memory of the object.
        """

    def publish(self, len: int) -> int:
        """
        Publish len bytes. Returns the number of rings delivered to.
        Further memoryview(slot) requests raise BufferError.
        """

    def __len__(self) -> int: ...

    @property
    def published(self) -> bool: ...

    @property
    def valid(self) -> bool:
        """False after publish() or another Publisher.allocate().

        Existing buffers cannot be revoked; stop using them before either call.
        """

    def __repr__(self) -> str: ...

class Publisher:
    def __init__(self, region: SharedRegion) -> None: ...

    def send(self, data: bytes) -> int:
        """
        Copy `data` into a slot and publish (atomic convenience).  Returns the number of bytes written.  Raises ValueError if the message exceeds max_payload_size, BlockingIOError if the slot pool is exhausted, OSError on other failures.
        """

    def allocate(self) -> AllocatedSlot | None:
        """
        Reserve a slot, or return None if the pool is exhausted.
        Fill it through memoryview(slot) or numpy.asarray(slot), then publish(len).
        Supersedes the previous reservation: that AllocatedSlot refuses publish()
        and new memoryview() requests.  Buffers already exported from it cannot be
        revoked; writing through one after this call corrupts whichever
        reservation now holds the slot.
        """

    @property
    def dropped(self) -> int:
        """Per-ring delivery drops (CAS contention or pool exhaustion)."""

    def __repr__(self) -> str: ...

class Subscriber:
    def __init__(self, region: SharedRegion) -> None: ...

    def try_receive(self) -> object:
        """
        Non-blocking receive.  Returns bytes on success, None if no message is available.
        """

    def receive(self, timeout: datetime.timedelta | float) -> object:
        """
        Blocking receive with timeout (timedelta).  Releases the GIL while waiting.  Returns bytes on success, None on timeout.
        """

    def try_receive_view(self) -> SampleView | None:
        """
        Non-blocking zero-copy receive.  Returns a SampleView (pins the slot) or None.
        """

    def receive_view(self, timeout: datetime.timedelta | float) -> SampleView | None:
        """
        Blocking zero-copy receive (timedelta timeout).  Releases the GIL.  Returns a SampleView or None on timeout.
        """

    @property
    def lost(self) -> int:
        """
        Messages the subscriber's ring overflowed past — the publisher evicted them before this subscriber drained.
        """

    @property
    def drain_timeouts(self) -> int:
        """
        Count of times the subscriber gave up waiting for an in-flight publisher during teardown.
        """

    def __repr__(self) -> str: ...

    def __iter__(self) -> Subscriber: ...

    def __next__(self) -> bytes: ...

class BlackboardStatus(enum.Enum):
    Ok = 0

    Missing = 1

    Unset = 2

    Truncated = 3

    Busy = 4

    SizeMismatch = 5

class BlackboardConfig:
    def __init__(self) -> None: ...

    @property
    def capacity(self) -> int: ...

    @capacity.setter
    def capacity(self, arg: int, /) -> None: ...

    @property
    def max_value_size(self) -> int: ...

    @max_value_size.setter
    def max_value_size(self, arg: int, /) -> None: ...

    @property
    def identity(self) -> int: ...

    @identity.setter
    def identity(self, arg: int, /) -> None: ...

    def __repr__(self) -> str: ...

class KeyStatus:
    @property
    def key(self) -> str: ...

    @property
    def value_len(self) -> int: ...

    @property
    def updated_at_ns(self) -> int: ...

    @property
    def update_count(self) -> int: ...

    @property
    def owner_pid(self) -> int: ...

    @property
    def owner_node(self) -> str: ...

    @property
    def owner_alive(self) -> bool: ...

    def __repr__(self) -> str: ...

class ReadOutcome:
    @property
    def status(self) -> BlackboardStatus: ...

    @property
    def data(self) -> bytes: ...

    @property
    def updated_at_ns(self) -> int: ...

    @property
    def update_count(self) -> int: ...

    def __len__(self) -> int: ...

    def __bool__(self) -> bool: ...

    def __repr__(self) -> str: ...

class BlackboardWriter:
    def write(self, data: bytes) -> bool:
        """
        Publish a new value.  Returns False if the value exceeds the board's max_value_size, or if this writer no longer owns the key; the previous value is left untouched either way.
        """

    def release(self) -> None:
        """
        Drop ownership now instead of at destruction.  The value, its timestamp and its update count all survive.
        """

    @property
    def key(self) -> str: ...

    @property
    def valid(self) -> bool: ...

    def __repr__(self) -> str: ...

class BlackboardReader:
    def read(self) -> ReadOutcome:
        """
        Copy the current value.  Returns a ReadOutcome.  Values are always copied -- there is no memoryview form, because a writer may overwrite the cell mid-read.
        """

    def owner_alive(self) -> bool:
        """
        Probe whether the key's owner process still exists.  Costs one OS call -- not a hot-path call.
        """

    @property
    def key(self) -> str: ...

    def __repr__(self) -> str: ...

class Blackboard:
    @staticmethod
    def open_or_create(namespace: str, name: str, cfg: BlackboardConfig = ..., owner_name: str = '') -> Blackboard:
        """Open the blackboard SHM for (namespace, name), creating it if absent."""

    @staticmethod
    def try_open(namespace: str, name: str) -> Blackboard | None:
        """Open an existing blackboard; returns None if none exists."""

    @staticmethod
    def unlink(namespace: str, name: str) -> None:
        """Remove the blackboard SHM from the filesystem."""

    @staticmethod
    def shm_name(namespace: str, name: str) -> str: ...

    def declare(self, key: str, owner_node: str | None = None) -> BlackboardWriter:
        """
        Claim exclusive ownership of `key`.  Raises if a live process already owns it or the board is at capacity.
        """

    def observe(self, key: str) -> BlackboardReader:
        """
        Track `key` for O(1) reads.  Never creates it: a reader on a key that does not exist yet reads Missing, and starts returning Ok as soon as a writer declares and writes it.
        """

    @property
    def change_seq(self) -> int: ...

    def wait(self, last_seen: int, timeout: datetime.timedelta | float) -> bool:
        """
        Block until change_seq differs from `last_seen`, or `timeout` (a timedelta) elapses.  Releases the GIL while blocked.  Pass the change_seq you last acted on -- that is what closes the lost-wakeup window.
        """

    def snapshot(self) -> list[KeyStatus]:
        """
        Diagnostic copy of every active key.  Probes owner liveness (one OS call per key), so the GIL is released.
        """

    def sweep_stale(self) -> int:
        """
        Reclaim crash residue: free keys whose owner process is provably dead (destroying their values) and recover entries left mid-operation by a process that died.  Safe under live traffic.  Releases the GIL.
        """

    @property
    def name(self) -> str: ...

    @property
    def capacity(self) -> int: ...

    @property
    def max_value_size(self) -> int: ...

    def __repr__(self) -> str: ...

class BroadcastHandle:
    @property
    def pub(self) -> Publisher: ...

    @property
    def sub(self) -> Subscriber: ...

    def __repr__(self) -> str: ...

class Node:
    def __init__(self, name: str, namespace: str = 'kickmsg') -> None: ...

    def advertise(self, topic: str, cfg: Config = ...) -> Publisher: ...

    def subscribe(self, topic: str) -> Subscriber: ...

    def advertise_or_join(self, topic: str, cfg: Config) -> Publisher: ...

    def subscribe_or_create(self, topic: str, cfg: Config) -> Subscriber: ...

    def join_broadcast(self, channel: str, cfg: Config = ...) -> BroadcastHandle: ...

    def create_mailbox(self, tag: str, cfg: Config = ...) -> Subscriber: ...

    def open_mailbox(self, owner_node: str, tag: str) -> Publisher: ...

    def blackboard(self, name: str, cfg: BlackboardConfig = ...) -> Blackboard: ...

    def unlink_blackboard(self, name: str) -> None: ...

    def unlink_topic(self, topic: str) -> None: ...

    def unlink_broadcast(self, channel: str) -> None: ...

    def unlink_mailbox(self, tag: str, owner_node: str | None = None) -> None: ...

    def topic_schema(self, topic: str) -> SchemaInfo | None: ...

    def topic_schema_blob(self, topic: str) -> bytes: ...

    def try_claim_topic_schema(self, topic: str, info: SchemaInfo, blob: bytes = b'') -> bool: ...

    @property
    def name(self) -> str: ...

    @property
    def namespace(self) -> str: ...

    def __repr__(self) -> str: ...
