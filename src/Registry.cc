#include "kickmsg/Registry.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <unordered_map>

#include "kickmsg/Naming.h"
#include "kickmsg/os/Process.h"
#include "kickmsg/os/Time.h"

namespace kickmsg
{
    namespace
    {
        /// Mark the row as being written. The following release fence orders field stores.
        void open_generation(std::atomic<uint32_t>& generation)
        {
            uint32_t g = generation.load(std::memory_order_relaxed);
            generation.store((g + 1) | 1u, std::memory_order_relaxed);
        }

        /// Mark the row as settled and return the stored generation. The caller publishes
        /// preceding writes with a fence.
        uint32_t settle_generation(std::atomic<uint32_t>& generation)
        {
            uint32_t g       = generation.load(std::memory_order_relaxed);
            uint32_t settled = (g + 2) & ~1u;
            generation.store(settled, std::memory_order_relaxed);
            return settled;
        }

        bool acquire_generation(std::atomic<uint32_t>& generation, uint32_t validated)
        {
            // An even-to-odd CAS holds the row until its holder settles it.
            if ((validated & 1u) != 0)
            {
                return false;
            }
            uint32_t expected = validated;
            return generation.compare_exchange_strong(
                expected, validated + 1,
                std::memory_order_acq_rel, std::memory_order_relaxed);
        }

        constexpr std::size_t NAME_BUFFER = std::max({registry::SHM_NAME_MAX, registry::TOPIC_NAME_MAX,
                                                      registry::NODE_NAME_MAX});

        /// Truncate to field_size - 1 bytes so the stored name stays NUL-terminated.
        void store_name(std::atomic<uint64_t>* field, std::size_t field_size, std::string const& name)
        {
            char bytes[NAME_BUFFER] = {};
            std::memcpy(bytes, name.data(), std::min(name.size(), field_size - 1));
            store_words(field, bytes, field_size);
        }

        std::string load_name(std::atomic<uint64_t> const* field, std::size_t field_size)
        {
            char bytes[NAME_BUFFER];
            load_words(bytes, field, field_size);
            return std::string(bytes, ::strnlen(bytes, field_size));
        }

        using ShmNameBytes = std::array<char, registry::SHM_NAME_MAX>;

        /// The bytes store_name writes for `shm_name`, so rows compare without a copy.
        ShmNameBytes stored_shm_name(std::string const& shm_name)
        {
            ShmNameBytes bytes{};
            std::memcpy(bytes.data(), shm_name.data(), std::min(shm_name.size(), bytes.size() - 1));
            return bytes;
        }

        /// True for an Active row named `key` whose generation stays even and unchanged
        /// across the read; `generation` is then the one read.
        bool region_named(RegionEntry const& e, ShmNameBytes const& key, uint32_t& generation)
        {
            if (e.state.load(std::memory_order_acquire) != registry::Active)
            {
                return false;
            }
            uint32_t g1 = e.generation.load(std::memory_order_acquire);
            if ((g1 & 1u) != 0)
            {
                return false;
            }

            ShmNameBytes stored;
            load_words(stored.data(), e.shm_name, stored.size());

            // Keep the name read before the generation and state recheck.
            std::atomic_thread_fence(std::memory_order_acquire);
            if (e.generation.load(std::memory_order_acquire) != g1
                or e.state.load(std::memory_order_acquire) != registry::Active
                or stored != key)
            {
                return false;
            }
            generation = g1;
            return true;
        }

        /// Copy an Active row whose generation stays even and unchanged across the copy.
        bool read_region(RegionEntry const& e, RegionRecord& out)
        {
            if (e.state.load(std::memory_order_acquire) != registry::Active)
            {
                return false;
            }
            uint32_t g1 = e.generation.load(std::memory_order_acquire);
            if ((g1 & 1u) != 0)
            {
                return false;
            }

            out.created_at_ns = e.created_at_ns.load(std::memory_order_relaxed);
            out.channel_type  = e.channel_type.load(std::memory_order_relaxed);
            out.kind          = e.kind.load(std::memory_order_relaxed);
            out.shm_name      = load_name(e.shm_name,   sizeof(e.shm_name));
            out.topic_name    = load_name(e.topic_name, sizeof(e.topic_name));

            // Keep field reads before the generation and state recheck.
            std::atomic_thread_fence(std::memory_order_acquire);
            if (e.generation.load(std::memory_order_acquire) != g1
                or e.state.load(std::memory_order_acquire) != registry::Active)
            {
                return false;
            }
            return true;
        }

        /// Claim `e` if Free and publish what `write_fields` stores; `settled` receives the
        /// even generation it ends with. False if the row was not Free.
        template <typename Entry, typename WriteFields>
        bool claim_row(Entry& e, WriteFields&& write_fields, uint32_t& settled)
        {
            uint32_t expected = registry::Free;
            if (not e.state.compare_exchange_strong(expected, registry::Claiming,
                    std::memory_order_acq_rel, std::memory_order_relaxed))
            {
                return false;
            }

            // Mark the row odd before changing fields that a reader may still copy.
            open_generation(e.generation);
            std::atomic_thread_fence(std::memory_order_release);
            write_fields(e);
            e.state.store(registry::Active, std::memory_order_release);

            // Publish an even generation only after all fields and state are set.
            std::atomic_thread_fence(std::memory_order_release);
            settled = settle_generation(e.generation);
            return true;
        }

        /// Retire a row validated at `generation`, running `clear_fields` while it is held.
        /// False, without touching the row, if it was retired or reused since.
        template <typename Entry, typename ClearFields>
        bool retire_row(Entry& e, uint32_t generation, ClearFields&& clear_fields)
        {
            if (not acquire_generation(e.generation, generation))
            {
                return false;
            }

            // Reclaiming keeps removers, sweepers and claimants off the row until Free.
            e.state.store(registry::Reclaiming, std::memory_order_release);
            // A reader that sees the settled generation must not still see Active: it would
            // hand a later remover a generation that matches this row once it is Free.
            std::atomic_thread_fence(std::memory_order_release);
            clear_fields(e);
            settle_generation(e.generation);

            uint32_t reclaiming = registry::Reclaiming;
            e.state.compare_exchange_strong(reclaiming, registry::Free,
                                            std::memory_order_release, std::memory_order_relaxed);
            return true;
        }

        void retire_region(RegionEntry& e, uint32_t generation)
        {
            retire_row(e, generation, [](RegionEntry&) {});
        }
    }

    bool acquire_tenancy(ParticipantEntry& e, uint32_t generation)
    {
        return acquire_generation(e.generation, generation);
    }

    std::size_t Registry::region_size(uint32_t capacity)
    {
        return sizeof(RegistryHeader)
             + static_cast<std::size_t>(capacity) * (sizeof(ParticipantEntry) + sizeof(RegionEntry));
    }

    std::string Registry::make_shm_name(std::string const& kmsg_namespace)
    {
        return compose_shm_name(sanitize_shm_component(kmsg_namespace, "namespace"), "registry");
    }

    RegistryHeader* Registry::header()
    {
        return static_cast<RegistryHeader*>(shm_.address());
    }

    RegistryHeader const* Registry::header() const
    {
        return static_cast<RegistryHeader const*>(shm_.address());
    }

    ParticipantEntry* Registry::entries()
    {
        return reinterpret_cast<ParticipantEntry*>(
            static_cast<uint8_t*>(shm_.address()) + sizeof(RegistryHeader));
    }

    ParticipantEntry const* Registry::entries() const
    {
        return reinterpret_cast<ParticipantEntry const*>(
            static_cast<uint8_t const*>(shm_.address()) + sizeof(RegistryHeader));
    }

    RegionEntry* Registry::region_entries()
    {
        return reinterpret_cast<RegionEntry*>(entries() + capacity_);
    }

    RegionEntry const* Registry::region_entries() const
    {
        return reinterpret_cast<RegionEntry const*>(entries() + capacity_);
    }

    uint32_t Registry::capacity() const
    {
        return capacity_;
    }

    void Registry::init_as_creator(uint32_t capacity)
    {
        std::memset(shm_.address(), 0, region_size(capacity));

        auto* h = header();
        h->version  = registry::VERSION;
        h->capacity = capacity;
        capacity_   = capacity;

        // MAGIC published last -- readers spin on it with acquire.
        h->magic.store(registry::MAGIC, std::memory_order_release);
    }

    std::optional<Registry> Registry::spin_open(std::string const& name)
    {
        for (int i = 0; i < 200; ++i)
        {
            SharedMemory shm;
            // A creator sizes the object before stamping it; smaller means it is not ready yet.
            if (shm.try_open(name) and shm.size() >= sizeof(RegistryHeader))
            {
                auto const* h = static_cast<RegistryHeader const*>(shm.address());
                if (h->magic.load(std::memory_order_acquire) == registry::MAGIC)
                {
                    if (h->version != registry::VERSION)
                    {
                        throw VersionMismatch("Registry version mismatch on " + name +
                            ": stamped by an incompatible kickmsg build; stop its users and "
                            "remove it with Registry::unlink()");
                    }
                    // Bound the entry array by the mapped size. Read once: walks use only
                    // this validated copy, since a peer can rewrite the header later.
                    uint32_t    cap   = h->capacity;
                    std::size_t avail = shm.size() - sizeof(RegistryHeader);
                    if (cap > avail / (sizeof(ParticipantEntry) + sizeof(RegionEntry)))
                    {
                        throw std::runtime_error("Registry capacity exceeds segment on " + name);
                    }
                    Registry out;
                    out.name_     = name;
                    out.shm_      = std::move(shm);
                    out.capacity_ = cap;
                    return out;
                }
            }
            kickmsg::sleep(10ms);
        }
        return std::nullopt;
    }

    Registry Registry::open_or_create(std::string const& kmsg_namespace, uint32_t capacity)
    {
        if (capacity == 0)
        {
            throw std::invalid_argument("Registry capacity must be > 0");
        }

        std::string name  = make_shm_name(kmsg_namespace);
        std::size_t bytes = region_size(capacity);

        {
            Registry r;
            r.name_ = name;
            if (r.shm_.try_create(name, bytes))
            {
                r.init_as_creator(capacity);
                return r;
            }
        }

        auto opened = spin_open(name);
        if (opened.has_value())
        {
            return std::move(*opened);
        }
        throw std::runtime_error("Timed out waiting for registry init: " + name);
    }

    std::optional<Registry> Registry::try_open(std::string const& kmsg_namespace)
    {
        std::string  name = make_shm_name(kmsg_namespace);
        SharedMemory probe;
        if (not probe.try_open(name))
        {
            return std::nullopt;
        }
        return spin_open(name);
    }

    void Registry::unlink(std::string const& kmsg_namespace)
    {
        SharedMemory::unlink(make_shm_name(kmsg_namespace));
    }

    void Registry::unlink_region(std::string const& kmsg_namespace, std::string const& shm_name)
    {
        try
        {
            auto reg = try_open(kmsg_namespace);
            if (reg.has_value())
            {
                reg->remove_region(shm_name);
            }
        }
        catch (std::exception const&)
        {
            // Unlinking must still work when the registry is unusable, e.g. from another build.
        }
        SharedMemory::unlink(shm_name);
    }

    uint32_t Registry::register_participant(std::string const& shm_name,
                                            std::string const& topic_name,
                                            channel::Type      channel_type,
                                            registry::Kind     kind,
                                            registry::Role     role,
                                            std::string const& node_name)
    {
        auto try_claim = [&]() -> uint32_t
        {
            auto*    es  = entries();
            uint32_t cap = capacity_;

            uint64_t my_pid       = current_pid();
            uint64_t my_starttime = process_starttime(my_pid);
            uint64_t now_ns       = static_cast<uint64_t>(
                                        kickmsg::since_epoch().count());

            auto write_fields = [&](ParticipantEntry& e)
            {
                // The release-store of pid also publishes pid_starttime.
                e.pid_starttime.store(my_starttime, std::memory_order_relaxed);
                e.pid.store(my_pid, std::memory_order_release);

                // Relaxed: the release-store of Active in claim_row publishes these.
                e.channel_type.store(static_cast<uint32_t>(channel_type), std::memory_order_relaxed);
                e.role.store(static_cast<uint32_t>(role), std::memory_order_relaxed);
                e.kind.store(static_cast<uint32_t>(kind), std::memory_order_relaxed);
                e.created_at_ns.store(now_ns, std::memory_order_relaxed);

                store_name(e.shm_name,   sizeof(e.shm_name),   shm_name);
                store_name(e.topic_name, sizeof(e.topic_name), topic_name);
                store_name(e.node_name,  sizeof(e.node_name),  node_name);
                std::memset(e._padding, 0, sizeof(e._padding));
            };

            uint32_t settled = 0;
            for (uint32_t i = 0; i < cap; ++i)
            {
                if (claim_row(es[i], write_fields, settled))
                {
                    return i;
                }
            }
            return INVALID_SLOT;
        };

        uint32_t slot = try_claim();
        if (slot != INVALID_SLOT)
        {
            return slot;
        }
        // Bound retries when concurrent registrations compete for freed rows.
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            if (sweep_stale() == 0)
            {
                break;
            }
            slot = try_claim();
            if (slot != INVALID_SLOT)
            {
                return slot;
            }
        }
        return INVALID_SLOT;
    }

    void Registry::deregister(uint32_t slot_index)
    {
        if (slot_index == INVALID_SLOT)
        {
            return;
        }
        auto* es = entries();
        if (slot_index >= capacity_)
        {
            return;
        }
        auto& e = es[slot_index];

        // Keep descriptive fields for concurrent readers. Clear identity under
        // Reclaiming and publish Free last, after all metadata writes.
        uint32_t expected = registry::Active;
        if (not e.state.compare_exchange_strong(expected, registry::Reclaiming,
                std::memory_order_acq_rel, std::memory_order_relaxed))
        {
            return;
        }

        // Order the state change before clearing identity.
        std::atomic_thread_fence(std::memory_order_release);
        open_generation(e.generation);
        e.pid.store(0, std::memory_order_relaxed);
        e.pid_starttime.store(0, std::memory_order_relaxed);
        settle_generation(e.generation);

        // Sweeps skip our Reclaiming hold; publish Free only after all writes.
        std::atomic_thread_fence(std::memory_order_release);
        uint32_t retiring = registry::Reclaiming;
        e.state.compare_exchange_strong(retiring, registry::Free,
                                        std::memory_order_release,
                                        std::memory_order_relaxed);
    }

    std::vector<Participant> Registry::snapshot() const
    {
        auto const* es  = entries();
        uint32_t    cap = capacity_;

        std::vector<Participant> out;
        out.reserve(cap);
        for (uint32_t i = 0; i < cap; ++i)
        {
            uint32_t s1 = es[i].state.load(std::memory_order_acquire);
            if (s1 != registry::Active)
            {
                continue;
            }
            uint32_t g1 = es[i].generation.load(std::memory_order_acquire);
            if ((g1 & 1u) != 0)
            {
                continue;
            }

            Participant p{};
            p.pid           = es[i].pid.load(std::memory_order_relaxed);
            p.pid_starttime = es[i].pid_starttime.load(std::memory_order_relaxed);
            p.created_at_ns = es[i].created_at_ns.load(std::memory_order_relaxed);
            p.channel_type  = es[i].channel_type.load(std::memory_order_relaxed);
            p.role          = es[i].role.load(std::memory_order_relaxed);
            p.kind          = es[i].kind.load(std::memory_order_relaxed);
            p.shm_name   = load_name(es[i].shm_name,   sizeof(es[i].shm_name));
            p.topic_name = load_name(es[i].topic_name, sizeof(es[i].topic_name));
            p.node_name  = load_name(es[i].node_name,  sizeof(es[i].node_name));

            // Keep field reads before the generation and state recheck.
            std::atomic_thread_fence(std::memory_order_acquire);
            uint32_t g2 = es[i].generation.load(std::memory_order_acquire);
            uint32_t s2 = es[i].state.load(std::memory_order_acquire);
            if (s2 != registry::Active or g1 != g2)
            {
                continue;
            }
            out.push_back(std::move(p));
        }
        return out;
    }

    bool Registry::add_region(std::string const& shm_name,
                              std::string const& topic_name,
                              channel::Type      channel_type,
                              registry::Kind     kind)
    {
        auto*        es  = region_entries();
        uint32_t     cap = capacity_;
        ShmNameBytes key = stored_shm_name(shm_name);

        uint32_t generation = 0;
        for (uint32_t i = 0; i < cap; ++i)
        {
            if (region_named(es[i], key, generation))
            {
                return true;
            }
        }

        uint64_t now_ns = static_cast<uint64_t>(kickmsg::since_epoch().count());
        auto write_fields = [&](RegionEntry& e)
        {
            // Relaxed: the release-store of Active in claim_row publishes these.
            e.channel_type.store(static_cast<uint32_t>(channel_type), std::memory_order_relaxed);
            e.kind.store(static_cast<uint32_t>(kind), std::memory_order_relaxed);
            e.created_at_ns.store(now_ns, std::memory_order_relaxed);
            store_name(e.shm_name,   sizeof(e.shm_name),   shm_name);
            store_name(e.topic_name, sizeof(e.topic_name), topic_name);
        };

        for (uint32_t i = 0; i < cap; ++i)
        {
            // Not reloaded later: a racer may already have retired the row and a claimant reused it.
            uint32_t mine = 0;
            if (not claim_row(es[i], write_fields, mine))
            {
                continue;
            }

            // Racing first attaches each claim a row. Each keeps only the lowest-index row it
            // sees; the seq_cst fence makes at least one of any two racers see the other.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            bool kept_lower = false;
            for (uint32_t j = 0; j < cap; ++j)
            {
                if (j == i or not region_named(es[j], key, generation))
                {
                    continue;
                }
                if (j < i and not kept_lower)
                {
                    kept_lower = true;
                    retire_region(es[i], mine);
                }
                else
                {
                    retire_region(es[j], generation);
                }
            }
            return true;
        }
        return false;
    }

    void Registry::remove_region(std::string const& shm_name)
    {
        auto*        es  = region_entries();
        uint32_t     cap = capacity_;
        ShmNameBytes key = stored_shm_name(shm_name);

        uint32_t generation = 0;
        for (uint32_t i = 0; i < cap; ++i)
        {
            if (region_named(es[i], key, generation))
            {
                retire_region(es[i], generation);
            }
        }
    }

    std::vector<RegionRecord> Registry::regions() const
    {
        auto const* es  = region_entries();
        uint32_t    cap = capacity_;

        std::vector<RegionRecord> out;
        RegionRecord row;
        for (uint32_t i = 0; i < cap; ++i)
        {
            if (read_region(es[i], row))
            {
                out.push_back(row);
            }
        }

        std::sort(out.begin(), out.end(),
                  [](RegionRecord const& a, RegionRecord const& b)
                  { return a.shm_name < b.shm_name; });
        auto duplicates = std::unique(out.begin(), out.end(),
                                      [](RegionRecord const& a, RegionRecord const& b)
                                      { return a.shm_name == b.shm_name; });
        out.erase(duplicates, out.end());
        return out;
    }

    std::vector<TopicSummary> Registry::list_topics() const
    {
        auto listed = regions();
        auto raw    = snapshot();

        std::unordered_map<std::string, TopicSummary> by_shm;
        by_shm.reserve(listed.size() + raw.size());

        for (auto const& region : listed)
        {
            auto& sum         = by_shm[region.shm_name];
            sum.shm_name      = region.shm_name;
            sum.topic_name    = region.topic_name;
            sum.channel_type  = region.channel_type;
            sum.kind          = region.kind;
            sum.created_at_ns = region.created_at_ns;
        }

        for (auto const& p : raw)
        {
            auto [iter, inserted] = by_shm.try_emplace(p.shm_name);
            auto& sum = iter->second;
            if (inserted)
            {
                sum.shm_name     = p.shm_name;
                sum.topic_name   = p.topic_name;
                sum.channel_type = p.channel_type;
                sum.kind         = p.kind;
            }

            bool alive  = not owner_is_dead(p.pid, p.pid_starttime);
            bool is_pub = (p.role == registry::Publisher  or p.role == registry::Both);
            bool is_sub = (p.role == registry::Subscriber or p.role == registry::Both);

            if (is_pub)
            {
                if (alive)
                {
                    sum.producers.push_back(p);
                }
                else
                {
                    sum.stall_producers.push_back(p);
                }
            }
            if (is_sub)
            {
                if (alive)
                {
                    sum.consumers.push_back(p);
                }
                else
                {
                    sum.stall_consumers.push_back(p);
                }
            }
        }

        std::vector<TopicSummary> out;
        out.reserve(by_shm.size());
        for (auto& [_, sum] : by_shm)
        {
            out.push_back(std::move(sum));
        }
        std::sort(out.begin(), out.end(),
                  [](TopicSummary const& a, TopicSummary const& b)
                  { return a.shm_name < b.shm_name; });
        return out;
    }

    uint32_t Registry::sweep_stale()
    {
        auto*    es  = entries();
        uint32_t cap = capacity_;

        uint32_t freed = 0;
        for (uint32_t i = 0; i < cap; ++i)
        {
            uint32_t s = es[i].state.load(std::memory_order_acquire);
            // A Reclaiming owner may still be writing, even with pid == 0.
            // Sweeps leave these rows alone; a crash can strand the slot.
            if (s != registry::Active and s != registry::Claiming)
            {
                continue;
            }
            // Validate that pid and start time belong to the same generation.
            // The acquire-load of pid pairs with registration's release-store.
            uint32_t g1           = es[i].generation.load(std::memory_order_acquire);
            if ((g1 & 1u) != 0)
            {
                // An odd row may belong to a writer or another sweeper.
                continue;
            }
            uint64_t pid          = es[i].pid.load(std::memory_order_acquire);
            uint64_t stored_start = es[i].pid_starttime.load(
                                        std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (es[i].generation.load(std::memory_order_acquire) != g1)
            {
                continue;  // spliced across a tenancy change
            }

            if (pid == 0)
            {
                // The claimant has not published its identity yet.
                continue;
            }
            if (not owner_is_dead(pid, stored_start))
            {
                continue;
            }

            // Only the even generation whose owner was checked: a changed or already-held
            // generation fails without touching the row.
            bool retired = retire_row(es[i], g1, [](ParticipantEntry& e)
            {
                // Relaxed: the release CAS to Free in retire_row publishes these.
                e.pid.store(0, std::memory_order_relaxed);
                e.pid_starttime.store(0, std::memory_order_relaxed);
            });
            if (retired)
            {
                ++freed;
            }
        }
        return freed;
    }
}
