#ifndef KICKMSG_NODE_H
#define KICKMSG_NODE_H

#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "kickmsg/Region.h"
#include "kickmsg/Publisher.h"
#include "kickmsg/Subscriber.h"
#include "kickmsg/Registry.h"
#include "kickmsg/Blackboard.h"

namespace kickmsg
{
    struct BroadcastHandle
    {
        Publisher  pub;
        Subscriber sub;
    };

    /// High-level messaging node: manages shared-memory regions and provides
    /// Publisher/Subscriber handles for topic-centric communication.
    ///
    /// Lifetime: the Node owns the underlying shared-memory mappings. All
    /// Publisher, Subscriber, BroadcastHandle, and Blackboard::Writer /
    /// Blackboard::Reader objects reachable through this Node hold raw
    /// pointers into the mapped memory. They MUST NOT outlive the Node that
    /// created them -- destroying the Node unmaps the memory and silently
    /// invalidates all outstanding handles.
    class Node
    {
    public:
        // Name components (node name, namespace, topic, channel,
        // owner, tag) are sanitized into a POSIX-shm-compatible form:
        // leading '/' is stripped, interior '/' becomes '.', and any char
        // outside [A-Za-z0-9._-] becomes '_'. This lets callers pass
        // ROS-style paths like "/robot/arm/joint1" directly -- the region
        // ends up at "/<namespace>_robot.arm.joint1" in /dev/shm, still
        // human-readable (no hashing). A component that sanitizes to the
        // empty string throws std::invalid_argument.
        Node(std::string const& name, std::string const& kmsg_namespace = "kickmsg");

        /// Deregisters every participant entry this Node holds in the
        /// namespace's registry.  The regions stay listed until unlinked.
        ~Node();

        // Explicit non-copyable / move-only.  Node already holds SharedRegion
        // values (move-only), so it's non-copyable de facto; declaring it
        // explicitly short-circuits SFINAE probes from binding frameworks
        // that would otherwise eagerly instantiate the internal container's
        // copy machinery to check copyability.
        Node(Node const&)            = delete;
        Node& operator=(Node const&) = delete;
        Node(Node&&) noexcept        = default;
        Node& operator=(Node&&) noexcept = default;

        // --- PubSub (topic-centric, 1-to-N by convention) ---
        //
        // Strict variants assume a fixed startup order:
        //   advertise() creates the region (publisher must arrive first),
        //   subscribe() opens an existing one (subscriber arrives later).
        // On Windows, advertise() and create_mailbox() throw while any process
        // still maps the name (e.g. a restarted publisher with live subscribers);
        // use the *_or_* variants there.
        //
        // The *_or_* variants relax that: either side may be the first to
        // materialize the region, mirroring join_broadcast()'s behavior.
        // Useful when startup order is unknown -- e.g. a listener service
        // starting before its data source.
        //
        // These variants take `cfg` by reference with NO default: either
        // side of the relaxed-order protocol may end up being the creator,
        // so both sides must agree on the channel geometry the creator
        // will stamp into the header (create_or_open's config_hash check
        // enforces that agreement on the open branch).
        //
        // Idempotency: calling advertise_or_join / subscribe_or_create
        // twice on the same topic from the same Node returns a second
        // independent Publisher/Subscriber handle that wraps the SAME
        // underlying region (emplace_or_reuse dedupes the SharedRegion).
        // The freshly-opened SharedRegion from the second call is
        // discarded.  Two Publisher handles on the same topic from the
        // same Node are NOT designed for concurrent use from separate
        // threads -- use one handle per thread instead.
        //
        // NOTE on cfg.schema: only the *creator* of the region bakes
        // cfg.schema and cfg.schema_blob into the header.  On the open branch
        // (region already exists) both are IGNORED and the existing region's
        // schema is preserved -- they are never part of the create_or_open
        // config-mismatch check.  cfg.schema_capacity is geometry: both sides
        // must pass the same value.  Use try_claim_topic_schema() afterwards
        // to publish a descriptor regardless of which side created the region.
        Publisher  advertise(char const* topic, channel::Config const& cfg = {},
                             WakeBackend* backend = nullptr);
        Subscriber subscribe(char const* topic);

        Publisher  advertise_or_join(char const* topic, channel::Config const& cfg,
                                     WakeBackend* backend = nullptr);
        Subscriber subscribe_or_create(char const* topic, channel::Config const& cfg);

        // --- Broadcast (N-to-N shared channel) ---
        BroadcastHandle join_broadcast(char const* channel, channel::Config const& cfg = {},
                                       WakeBackend* backend = nullptr);

        // --- Mailbox (N-to-1, max_subscribers=1) ---
        Subscriber create_mailbox(char const* tag, channel::Config const& cfg = {});
        Publisher  open_mailbox(char const* owner_node, char const* tag,
                                WakeBackend* backend = nullptr);

        // Relaxed-order mailbox: either side may arrive first. Mirrors
        // advertise_or_join / subscribe_or_create for strict pub/sub.
        // Both sides must pass `cfg` because either may end up being the
        // creator; max_subscribers is forced to 1 to preserve the mailbox
        // invariant regardless of cfg.
        Subscriber create_or_open_mailbox(char const* tag,
                                          channel::Config const& cfg);
        Publisher  open_or_create_mailbox(char const* owner_node, char const* tag,
                                          channel::Config const& cfg,
                                          WakeBackend* backend = nullptr);

        // --- Blackboard (key/value state; late readers see current values) ---
        //
        // Returns a reference into this Node's own map, so calling it twice
        // with the same name yields the SAME object. `cfg` is validated
        // against the creator's stamped geometry on every call; a mismatch
        // throws.
        Blackboard& blackboard(char const* name, blackboard::Config const& cfg = {});

        // --- Unlink helpers -----------------------------------------------
        //
        // Drop the region's registry row, then SharedMemory::unlink() it, with
        // the same name formatting used by advertise / subscribe /
        // join_broadcast / create_mailbox.  Safe to call whether or not this
        // node currently holds a region for that name -- unlink is a
        // filesystem-level operation on the SHM entry, independent of
        // in-process handles.

        void unlink_topic(char const* topic) const;
        void unlink_broadcast(char const* channel) const;
        /// Unlink the mailbox owned by `owner_node` (defaults to this node).
        void unlink_mailbox(char const* tag, char const* owner_node = nullptr) const;
        void unlink_blackboard(char const* name) const;

        // --- Optional payload schema descriptor ---
        //
        // The library never interprets schema bytes -- these accessors just
        // forward to the SharedRegion backing the topic. Mismatch policy
        // is entirely the caller's.

        /// Read the schema descriptor of a topic this node has joined.
        /// Returns nullopt if no schema is published or this node hasn't
        /// joined the topic.
        std::optional<SchemaInfo> topic_schema(char const* topic) const;

        /// Read the schema blob of a topic this node has joined. Empty if no
        /// blob is published or this node hasn't joined the topic.
        std::vector<uint8_t> topic_schema_blob(char const* topic) const;

        /// Atomically claim the schema slot on a topic this node has joined.
        /// Returns true if this call published the schema, false if someone
        /// else got there first (read back with topic_schema()).
        bool try_claim_topic_schema(char const* topic, SchemaInfo const& info,
                                    std::span<uint8_t const> blob = {});

        std::string const& name()           const { return name_; }
        std::string const& kmsg_namespace() const { return namespace_; }

        /// Identity a channel's region is stamped with. Hashes raw channel names,
        /// but sanitizes mailbox owners like Node names. The same hashes detect
        /// shm-name collisions and select wake addresses.
        uint64_t topic_identity(char const* topic) const;
        uint64_t broadcast_identity(char const* channel) const;
        uint64_t mailbox_identity(char const* owner, char const* tag) const;

    private:
        std::string make_topic_name(char const* topic) const;
        std::string make_broadcast_name(char const* channel) const;
        std::string make_mailbox_name(char const* owner, char const* tag) const;

        // unordered_map guarantees reference stability for elements
        // (only iterators are invalidated on rehash), so pointers
        // returned here remain valid across subsequent insertions.
        SharedRegion*       find_region(std::string const& shm_name);
        SharedRegion const* find_region(std::string const& shm_name) const;

        // Shared body of every *_or_* method: idempotent find, else
        // create_or_open, then touch_registry on both branches.
        // Instantiated for Publisher and Subscriber inside Node.cc.
        template <typename Handle, typename... Args>
        Handle create_or_open_handle(std::string const& shm_name,
                                     std::string const& topic_path,
                                     channel::Type      channel_type,
                                     registry::Kind     kind,
                                     registry::Role     role,
                                     channel::Config const& cfg,
                                     Args&&...              args);

        Registry& lazy_registry();

        /// Register `shm_name` with `role`, or upgrade the existing entry
        /// to `Both` if this Node already has one with the complementary
        /// role. Registry failures are logged and swallowed.
        void touch_registry(std::string const& shm_name,
                            std::string const& topic_name,
                            channel::Type      channel_type,
                            registry::Kind     kind,
                            registry::Role     role);

        std::string name_;
        std::string namespace_;
        // Keyed by SHM name for O(1) lookup.  A telemetry node on a
        // humanoid robot can easily hold 100-300 topics (joints × (meas,
        // target) + cameras + IMUs + force sensors + hands), so O(N)
        // linear search over a vector/deque starts to matter.  The
        // duplication with SharedRegion::name() costs ~30 B per entry --
        // negligible at any scale we care about.  unordered_map also
        // guarantees reference stability for elements (the mmap addresses
        // used by Publisher/Subscriber don't move on rehash).
        std::unordered_map<std::string, SharedRegion> regions_;

        // A second map rather than a variant over regions_: a Blackboard is a
        // different region type with its own MAGIC and layout, and
        // unordered_map's reference stability is what makes returning
        // Blackboard& safe.  Keyed by the logical name (regions_ is keyed by
        // shm name) so two logical names that sanitize alike stay distinct.
        std::unordered_map<std::string, Blackboard> blackboards_;

        struct RegistrySlot { uint32_t slot_index; registry::Role role; };
        std::unordered_map<std::string, RegistrySlot> registry_slots_;
        std::optional<Registry> registry_;
        bool registry_disabled_ = false;  ///< latched on first registry failure
        bool registry_full_warned_ = false;  ///< latched after first INVALID_SLOT log
        bool region_table_full_warned_ = false;
    };
}

#endif
