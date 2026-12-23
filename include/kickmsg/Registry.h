#ifndef KICKMSG_REGISTRY_H
#define KICKMSG_REGISTRY_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "kickmsg/types.h"
#include "kickmsg/os/SharedMemory.h"

namespace kickmsg
{
    namespace registry
    {
        constexpr uint32_t VERSION          = 6;
        constexpr uint64_t MAGIC            = 0x214745524B43494BULL; // "KICKREG!"
        // 4096 participant rows and 4096 region rows use 3.75 MiB per namespace.
        constexpr uint32_t DEFAULT_CAPACITY = 4096;
        // Holds any compose_shm_name result: 256 chars on Linux, 260 on Windows, plus NUL.
        constexpr std::size_t SHM_NAME_MAX   = 264;
        constexpr std::size_t TOPIC_NAME_MAX = 128;
        constexpr std::size_t NODE_NAME_MAX  = 64;

        enum Role : uint32_t
        {
            Publisher  = 1,
            Subscriber = 2,
            Both       = 3,  ///< Node is both producer and consumer on this channel
        };

        /// Logical channel kind; Mailbox and Pubsub share PubSub ring geometry.
        /// Readers must tolerate unknown values. New kinds do not change the layout.
        enum Kind : uint32_t
        {
            Pubsub     = 1,
            Broadcast  = 2,
            Mailbox    = 3,
            Blackboard = 4,
        };

        /// Snapshots include only Active rows with a stable even generation.
        /// Reclaiming rows are unavailable to registrants and sweepers.
        enum SlotState : uint32_t
        {
            Free       = 0,
            Claiming   = 1,
            Active     = 2,
            Reclaiming = 3,
        };
    }

    /// Shared-memory participant row. Use Registry::snapshot() to read it.
    /// Every field a snapshot reads is atomic; names are NUL-padded bytes moved only
    /// with store_words / load_words. Generation and state detect changes during a copy.
    /// Changing the layout requires a registry::VERSION bump.
    struct ParticipantEntry
    {
        std::atomic<uint32_t> state;
        std::atomic<uint32_t> channel_type;
        std::atomic<uint32_t> role;
        std::atomic<uint32_t> kind;
        /// Even means settled; odd means a writer or sweeper holds the row.
        std::atomic<uint32_t> generation;
        std::atomic<uint64_t> pid;            ///< release/acquire-accessed; inspected while state==Claiming
        std::atomic<uint64_t> pid_starttime;  ///< OS-reported start time, or 0 if unavailable
        std::atomic<uint64_t> created_at_ns;
        std::atomic<uint64_t> shm_name[registry::SHM_NAME_MAX / sizeof(uint64_t)];
        std::atomic<uint64_t> topic_name[registry::TOPIC_NAME_MAX / sizeof(uint64_t)];
        std::atomic<uint64_t> node_name[registry::NODE_NAME_MAX / sizeof(uint64_t)];
        uint8_t               _padding[8];
    };

    /// CAS the validated even generation to odd to acquire the row.
    /// Returns false without changes if the version differs or is already odd.
    /// The caller must verify owner death before acquisition.
    /// Odd rows left by a crash remain unavailable to live recovery.
    bool acquire_tenancy(ParticipantEntry& e, uint32_t generation);

    /// Shared-memory region row. Use Registry::regions() to read it.
    /// Same state and generation protocol as ParticipantEntry, without an owner:
    /// a row stays until remove_region(), whatever its participants do.
    struct RegionEntry
    {
        std::atomic<uint32_t> state;
        std::atomic<uint32_t> generation;
        std::atomic<uint32_t> channel_type;
        std::atomic<uint32_t> kind;
        std::atomic<uint64_t> created_at_ns;
        std::atomic<uint64_t> shm_name[registry::SHM_NAME_MAX / sizeof(uint64_t)];
        std::atomic<uint64_t> topic_name[registry::TOPIC_NAME_MAX / sizeof(uint64_t)];
        uint8_t               _padding[32];
    };

    /// Plain copyable snapshot of one participant.
    struct Participant
    {
        uint64_t    pid;
        uint64_t    pid_starttime;   ///< OS-reported boot-relative start time (0 if unknown)
        uint64_t    created_at_ns;
        uint32_t    channel_type;
        uint32_t    role;
        uint32_t    kind;            ///< registry::Kind
        std::string shm_name;        ///< POSIX SHM path — implementation detail
        std::string topic_name;      ///< User-facing logical path, leading '/'
        std::string node_name;
    };

    /// Plain copyable snapshot of one listed region.
    struct RegionRecord
    {
        uint64_t    created_at_ns;   ///< When the region was first listed
        uint32_t    channel_type;    ///< channel::Type
        uint32_t    kind;            ///< registry::Kind
        std::string shm_name;
        std::string topic_name;      ///< User-facing logical path, leading '/'
    };

    /// Participants grouped by shm_name, role, and process liveness.
    /// Role::Both appears in both producer and consumer lists.
    struct TopicSummary
    {
        std::string              shm_name;
        std::string              topic_name;     ///< User-facing logical path
        uint32_t                 channel_type;   ///< channel::Type
        uint32_t                 kind;           ///< registry::Kind
        uint64_t                 created_at_ns;  ///< When the region was first listed, 0 if unlisted
        std::vector<Participant> producers;
        std::vector<Participant> consumers;
        std::vector<Participant> stall_producers;
        std::vector<Participant> stall_consumers;
    };

    struct RegistryHeader
    {
        std::atomic<uint64_t> magic;
        uint32_t              version;
        uint32_t              capacity;
        uint8_t               _padding[48];
    };
    static_assert(sizeof(RegistryHeader) == CACHE_LINE,
        "RegistryHeader must be exactly one cache line");

    /// Shared-memory registry of the regions of a namespace and of their
    /// participants.  One per namespace at `/{namespace}_registry`.  Persists
    /// beyond any single process; remove with `unlink()`.
    class Registry
    {
    public:
        Registry() = default;
        ~Registry() = default;
        Registry(Registry const&) = delete;
        Registry& operator=(Registry const&) = delete;
        Registry(Registry&&) noexcept = default;
        Registry& operator=(Registry&&) noexcept = default;

        /// `capacity` is only used on the create branch; an existing
        /// registry keeps its creator's capacity. Throws VersionMismatch on an
        /// existing registry from another kickmsg build.
        static Registry open_or_create(std::string const& kmsg_namespace,
                                       uint32_t capacity = registry::DEFAULT_CAPACITY);

        /// Open without creating a region. Returns nullopt if absent; throws
        /// VersionMismatch on a registry from another kickmsg build.
        static std::optional<Registry> try_open(std::string const& kmsg_namespace);

        static void unlink(std::string const& kmsg_namespace);

        /// remove_region() from the namespace's registry if it opens, then unlink the
        /// segment. A registry that fails to open does not stop the unlink.
        static void unlink_region(std::string const& kmsg_namespace, std::string const& shm_name);

        /// Returns the claimed slot index, or `INVALID_SLOT` if the
        /// registry is full.
        uint32_t register_participant(std::string const& shm_name,
                                      std::string const& topic_name,
                                      channel::Type      channel_type,
                                      registry::Kind     kind,
                                      registry::Role     role,
                                      std::string const& node_name);

        /// Retire a slot still owned by the caller. INVALID_SLOT and non-Active
        /// rows are ignored. A stale index can retire a replacement owner.
        void deregister(uint32_t slot_index);

        /// Copy of all `Active` entries.  Does not filter by process
        /// liveness — callers use `process_exists()` if they need that.
        std::vector<Participant> snapshot() const;

        /// List `shm_name` until remove_region() drops it. Idempotent, also across racing
        /// callers; returns false only if the region table is full. A name longer than any
        /// platform allows is compared as stored, truncated to SHM_NAME_MAX - 1 bytes.
        /// A caller killed mid-call can leave a duplicate row, which regions() merges and
        /// remove_region() drops, or a row stuck mid-claim, lost until the registry is unlinked.
        bool add_region(std::string const& shm_name,
                        std::string const& topic_name,
                        channel::Type      channel_type,
                        registry::Kind     kind);

        /// Drop every row listing `shm_name`. Call it before unlinking the region, so
        /// an attach racing the unlink can only leave a row naming a missing region.
        void remove_region(std::string const& shm_name);

        /// Listed regions, one per shm_name, sorted by shm_name. A row outlives its
        /// region when the region is unlinked outside the registry, or on Windows once
        /// its last handle closes.
        std::vector<RegionRecord> regions() const;

        /// Topic-centric view of regions() and snapshot(): groups participants by
        /// shm_name and splits each group into producer/consumer and alive/stall
        /// lists (alive checked via `owner_is_dead()`, like sweep_stale()).  A listed region without
        /// participants has empty lists.  Results are sorted by shm_name.
        std::vector<TopicSummary> list_topics() const;

        /// Reclaim even-generation Active or Claiming rows whose owner is dead.
        /// Returns the number freed. Safe during live registration and concurrent sweeps.
        ///
        /// Odd generations and Reclaiming rows are skipped because their holder may
        /// still be writing. A crash in either state can strand a slot until the
        /// registry is replaced; live sweeping cannot safely recover it.
        uint32_t sweep_stale();

        std::string const& name() const { return name_; }
        uint32_t           capacity() const;

    private:
        static std::size_t region_size(uint32_t capacity);
        static std::string make_shm_name(std::string const& kmsg_namespace);
        static std::optional<Registry> spin_open(std::string const& name);
        void init_as_creator(uint32_t capacity);

        RegistryHeader*       header();
        RegistryHeader const* header() const;
        ParticipantEntry*     entries();
        ParticipantEntry const* entries() const;
        RegionEntry*          region_entries();
        RegionEntry const*    region_entries() const;

        SharedMemory shm_;
        std::string  name_;
        uint32_t     capacity_{0};  ///< Validated at open; the shared header copy is peer-writable
    };
}

#endif
