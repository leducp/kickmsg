#include "kickmsg/Node.h"

#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "kickmsg/Hash.h"
#include "kickmsg/Naming.h"

namespace kickmsg
{
    Node::Node(std::string const& name, std::string const& kmsg_namespace)
        : name_{sanitize_shm_component(name, "node")}
        , namespace_{sanitize_shm_component(kmsg_namespace, "namespace")}
    {
    }

    Node::~Node()
    {
        if (registry_.has_value())
        {
            for (auto const& [_, rs] : registry_slots_)
            {
                registry_->deregister(rs.slot_index);
            }
        }
        registry_slots_.clear();
    }

    Registry& Node::lazy_registry()
    {
        if (not registry_.has_value())
        {
            registry_.emplace(Registry::open_or_create(namespace_));
        }
        return *registry_;
    }

    namespace
    {
        /// Mailbox logical path: owner is part of the identity, so callers
        /// (both sender and recipient) see the same "/owner/tag" topic.
        std::string mailbox_topic(char const* owner, char const* tag)
        {
            std::string out = "/";
            out += sanitize_shm_component(owner, "mailbox owner");
            out += '/';
            out += tag;
            return out;
        }

        /// Chain one identity component: bytes, then length as a separator
        /// so ("ab","c") and ("a","bc") never hash alike.
        uint64_t identity_chain(std::string_view component, uint64_t identity)
        {
            identity = hash::fnv1a_64(component, identity);
            return hash::fnv1a_64(component.size(), identity);
        }

        /// Cache hits must validate identity and config because sanitized names can collide.
        void check_cached_identity(SharedRegion const& r, std::string const& shm_name,
                                   uint64_t expected_identity)
        {
            uint64_t stamped = r.header()->identity_hash;
            if (expected_identity != 0 and stamped != 0 and stamped != expected_identity)
            {
                throw std::runtime_error(std::string{"Identity mismatch on existing region (shm name collision): "} + shm_name);
            }
        }

        void check_cached_config(SharedRegion const& r, std::string const& shm_name,
                                 channel::Type type, channel::Config const& cfg)
        {
            if (r.header()->config_hash != compute_config_hash(type, cfg))
            {
                throw std::runtime_error(std::string{"Config mismatch on existing region: "} + shm_name);
            }
        }
    }

    void Node::touch_registry(std::string const& shm_name,
                              std::string const& topic_name,
                              channel::Type      channel_type,
                              registry::Kind     kind,
                              registry::Role     role)
    {
        if (registry_disabled_)
        {
            return;
        }
        auto warn_full = [&]()
        {
            if (registry_full_warned_)
            {
                return;
            }
            std::fprintf(stderr,
                "kickmsg: registry for namespace '%s' is full; "
                "participant '%s' on '%s' will not appear in discovery "
                "(further registry-full events suppressed on this Node)\n",
                namespace_.c_str(), name_.c_str(), shm_name.c_str());
            registry_full_warned_ = true;
        };
        try
        {
            auto& reg = lazy_registry();
            auto it = registry_slots_.find(shm_name);
            if (it != registry_slots_.end())
            {
                if (it->second.role != role and it->second.role != registry::Both)
                {
                    // Role changes use deregister/register. If the registry fills,
                    // try to restore the previous role.
                    reg.deregister(it->second.slot_index);
                    uint32_t slot = reg.register_participant(
                        shm_name, topic_name, channel_type, kind,
                        registry::Both, name_);
                    if (slot == INVALID_SLOT)
                    {
                        registry::Role prior = it->second.role;
                        uint32_t       fallback = reg.register_participant(
                            shm_name, topic_name, channel_type, kind,
                            prior, name_);
                        if (fallback == INVALID_SLOT)
                        {
                            warn_full();
                            registry_slots_.erase(it);
                            return;
                        }
                        it->second = RegistrySlot{fallback, prior};
                        return;
                    }
                    it->second = RegistrySlot{slot, registry::Both};
                }
                return;
            }

            if (not reg.add_region(shm_name, topic_name, channel_type, kind)
                and not region_table_full_warned_)
            {
                std::fprintf(stderr,
                    "kickmsg: region table of the registry for namespace '%s' is full; "
                    "region '%s' will not appear in discovery "
                    "(further region-table-full events suppressed on this Node)\n",
                    namespace_.c_str(), shm_name.c_str());
                region_table_full_warned_ = true;
            }
            uint32_t slot = reg.register_participant(
                shm_name, topic_name, channel_type, kind, role, name_);
            if (slot == INVALID_SLOT)
            {
                warn_full();
                return;
            }
            registry_slots_[shm_name] = RegistrySlot{slot, role};
        }
        catch (VersionMismatch const&)
        {
            // Not best-effort: a namespace mixing kickmsg versions cannot work.
            throw;
        }
        catch (std::exception const& e)
        {
            // Latch to avoid stderr spam on a Node that brings up many topics.
            std::fprintf(stderr,
                "kickmsg: registry unavailable for namespace '%s': %s "
                "(further registry failures will be silent on this Node)\n",
                namespace_.c_str(), e.what());
            registry_disabled_ = true;
        }
    }

    Publisher Node::advertise(char const* topic, channel::Config const& cfg,
                              WakeBackend* backend)
    {
        auto shm_name   = make_topic_name(topic);
        auto topic_path = with_leading_slash(topic);
        // Reuse cached regions; create() would replace the shared object.
        if (auto* r = find_region(shm_name))
        {
            check_cached_identity(*r, shm_name, topic_identity(topic));
            check_cached_config(*r, shm_name, channel::PubSub, cfg);
            touch_registry(shm_name, topic_path, channel::PubSub,
                           registry::Pubsub, registry::Publisher);
            return Publisher(*r, backend);
        }
        channel::Config stamped_cfg = cfg;
        stamped_cfg.identity = topic_identity(topic);
        auto [it, _]  = regions_.emplace(
            shm_name,
            SharedRegion::create(shm_name.c_str(), channel::PubSub, stamped_cfg, name_.c_str()));
        touch_registry(shm_name, topic_path, channel::PubSub,
                       registry::Pubsub, registry::Publisher);
        return Publisher(it->second, backend);
    }

    Subscriber Node::subscribe(char const* topic)
    {
        auto shm_name   = make_topic_name(topic);
        auto topic_path = with_leading_slash(topic);
        if (auto* r = find_region(shm_name))
        {
            check_cached_identity(*r, shm_name, topic_identity(topic));
            touch_registry(shm_name, topic_path, channel::PubSub,
                           registry::Pubsub, registry::Subscriber);
            return Subscriber(*r);
        }
        auto [it, _] = regions_.emplace(
            shm_name,
            SharedRegion::open(shm_name.c_str(), topic_identity(topic)));
        touch_registry(shm_name, topic_path, channel::PubSub,
                       registry::Pubsub, registry::Subscriber);
        return Subscriber(it->second);
    }

    template <typename Handle, typename... Args>
    Handle Node::create_or_open_handle(std::string const& shm_name,
                                       std::string const& topic_path,
                                       channel::Type      channel_type,
                                       registry::Kind     kind,
                                       registry::Role     role,
                                       channel::Config const& cfg,
                                       Args&&...              args)
    {
        if (auto* r = find_region(shm_name))
        {
            check_cached_identity(*r, shm_name, cfg.identity);
            check_cached_config(*r, shm_name, channel_type, cfg);
            touch_registry(shm_name, topic_path, channel_type, kind, role);
            return Handle(*r, std::forward<Args>(args)...);
        }
        auto [it, _] = regions_.emplace(
            shm_name,
            SharedRegion::create_or_open(
                shm_name.c_str(), channel_type, cfg, name_.c_str()));
        touch_registry(shm_name, topic_path, channel_type, kind, role);
        return Handle(it->second, std::forward<Args>(args)...);
    }

    Publisher Node::advertise_or_join(char const* topic, channel::Config const& cfg,
                                      WakeBackend* backend)
    {
        channel::Config stamped_cfg = cfg;
        stamped_cfg.identity = topic_identity(topic);
        return create_or_open_handle<Publisher>(
            make_topic_name(topic), with_leading_slash(topic),
            channel::PubSub, registry::Pubsub, registry::Publisher, stamped_cfg, backend);
    }

    Subscriber Node::subscribe_or_create(char const* topic, channel::Config const& cfg)
    {
        channel::Config stamped_cfg = cfg;
        stamped_cfg.identity = topic_identity(topic);
        return create_or_open_handle<Subscriber>(
            make_topic_name(topic), with_leading_slash(topic),
            channel::PubSub, registry::Pubsub, registry::Subscriber, stamped_cfg);
    }

    BroadcastHandle Node::join_broadcast(char const* channel, channel::Config const& cfg,
                                         WakeBackend* backend)
    {
        auto shm_name   = make_broadcast_name(channel);
        auto topic_path = with_leading_slash(channel);
        if (auto* r = find_region(shm_name))
        {
            check_cached_identity(*r, shm_name, broadcast_identity(channel));
            check_cached_config(*r, shm_name, channel::Broadcast, cfg);
            touch_registry(shm_name, topic_path, channel::Broadcast,
                           registry::Broadcast, registry::Both);
            return BroadcastHandle{Publisher{*r, backend}, Subscriber{*r}};
        }
        channel::Config stamped_cfg = cfg;
        stamped_cfg.identity = broadcast_identity(channel);
        auto [it, _] = regions_.emplace(
            shm_name,
            SharedRegion::create_or_open(
                shm_name.c_str(), channel::Broadcast, stamped_cfg, name_.c_str()));
        touch_registry(shm_name, topic_path, channel::Broadcast,
                       registry::Broadcast, registry::Both);
        return BroadcastHandle{Publisher{it->second, backend}, Subscriber{it->second}};
    }

    Subscriber Node::create_mailbox(char const* tag, channel::Config const& cfg)
    {
        channel::Config mbx_cfg = cfg;
        mbx_cfg.max_subscribers = 1;
        mbx_cfg.identity        = mailbox_identity(name_.c_str(), tag);
        auto shm_name   = make_mailbox_name(name_.c_str(), tag);
        auto topic_path = mailbox_topic(name_.c_str(), tag);
        // Reuse the region so a duplicate subscriber fails without replacing it.
        if (auto* r = find_region(shm_name))
        {
            check_cached_identity(*r, shm_name, mbx_cfg.identity);
            check_cached_config(*r, shm_name, channel::PubSub, mbx_cfg);
            touch_registry(shm_name, topic_path, channel::PubSub,
                           registry::Mailbox, registry::Subscriber);
            return Subscriber(*r);
        }
        auto [it, _]  = regions_.emplace(
            shm_name,
            SharedRegion::create(shm_name.c_str(), channel::PubSub, mbx_cfg, name_.c_str()));
        // Mailbox owner is the one who receives -- Subscriber role.
        touch_registry(shm_name, topic_path, channel::PubSub,
                       registry::Mailbox, registry::Subscriber);
        return Subscriber(it->second);
    }

    Publisher Node::open_mailbox(char const* owner_node, char const* tag,
                                 WakeBackend* backend)
    {
        auto shm_name   = make_mailbox_name(owner_node, tag);
        auto topic_path = mailbox_topic(owner_node, tag);
        if (auto* r = find_region(shm_name))
        {
            check_cached_identity(*r, shm_name, mailbox_identity(owner_node, tag));
            touch_registry(shm_name, topic_path, channel::PubSub,
                           registry::Mailbox, registry::Publisher);
            return Publisher(*r, backend);
        }
        auto [it, _] = regions_.emplace(
            shm_name,
            SharedRegion::open(shm_name.c_str(),
                               mailbox_identity(owner_node, tag)));
        // Mailbox sender is the Publisher side.
        touch_registry(shm_name, topic_path, channel::PubSub,
                       registry::Mailbox, registry::Publisher);
        return Publisher(it->second, backend);
    }

    Subscriber Node::create_or_open_mailbox(char const* tag,
                                            channel::Config const& cfg)
    {
        channel::Config mbx_cfg = cfg;
        mbx_cfg.max_subscribers = 1;
        mbx_cfg.identity        = mailbox_identity(name_.c_str(), tag);
        return create_or_open_handle<Subscriber>(
            make_mailbox_name(name_.c_str(), tag),
            mailbox_topic(name_.c_str(), tag),
            channel::PubSub, registry::Mailbox, registry::Subscriber, mbx_cfg);
    }

    Publisher Node::open_or_create_mailbox(char const* owner_node, char const* tag,
                                            channel::Config const& cfg,
                                            WakeBackend* backend)
    {
        channel::Config mbx_cfg = cfg;
        mbx_cfg.max_subscribers = 1;
        mbx_cfg.identity        = mailbox_identity(owner_node, tag);
        return create_or_open_handle<Publisher>(
            make_mailbox_name(owner_node, tag),
            mailbox_topic(owner_node, tag),
            channel::PubSub, registry::Mailbox, registry::Publisher, mbx_cfg, backend);
    }

    Blackboard& Node::blackboard(char const* name, blackboard::Config const& cfg)
    {
        // Use the logical name as the key; distinct names can sanitize to one path.
        std::string logical = name;
        auto        path    = with_leading_slash(name);

        auto it = blackboards_.find(logical);
        if (it == blackboards_.end())
        {
            it = blackboards_.emplace(
                logical,
                Blackboard::open_or_create(namespace_, name, cfg, name_.c_str())).first;
        }
        else
        {
            // A cache hit skips open_or_create, so its checks happen here too.
            auto const* h = it->second.header();
            if (h->config_hash != bb_config_hash(cfg))
            {
                throw std::runtime_error(
                    std::string("Blackboard config mismatch on ") + it->second.name());
            }
            // Same condition open_or_create applies: an unstamped region is
            // not a mismatch.
            if (cfg.identity != 0 and h->identity_hash != 0
                and h->identity_hash != cfg.identity)
            {
                throw std::runtime_error(
                    std::string("Blackboard identity mismatch on ") + it->second.name());
            }
        }

        // Producer/consumer is a per-key property here and is not known at
        // this point, so the row records Both; `kickmsg bb` surfaces the
        // per-key ownership.
        touch_registry(it->second.name(), path, channel::None,
                       registry::Blackboard, registry::Both);
        return it->second;
    }

    void Node::unlink_topic(char const* topic) const
    {
        Registry::unlink_region(namespace_, make_topic_name(topic));
    }

    void Node::unlink_broadcast(char const* channel) const
    {
        Registry::unlink_region(namespace_, make_broadcast_name(channel));
    }

    void Node::unlink_mailbox(char const* tag, char const* owner_node) const
    {
        char const* owner = owner_node;
        if (owner == nullptr)
        {
            owner = name_.c_str();
        }
        Registry::unlink_region(namespace_, make_mailbox_name(owner, tag));
    }

    std::optional<SchemaInfo> Node::topic_schema(char const* topic) const
    {
        auto const* region = find_region(make_topic_name(topic));
        if (region == nullptr)
        {
            return std::nullopt;
        }
        return region->schema();
    }

    std::vector<uint8_t> Node::topic_schema_blob(char const* topic) const
    {
        auto const* region = find_region(make_topic_name(topic));
        if (region == nullptr)
        {
            return {};
        }
        return region->schema_blob();
    }

    bool Node::try_claim_topic_schema(char const* topic, SchemaInfo const& info,
                                      std::span<uint8_t const> blob)
    {
        auto* region = find_region(make_topic_name(topic));
        if (region == nullptr)
        {
            return false;
        }
        return region->try_claim_schema(info, blob);
    }

    void Node::unlink_blackboard(char const* name) const
    {
        Registry::unlink_region(namespace_, Blackboard::shm_name(namespace_, name));
    }

    std::string Node::make_topic_name(char const* topic) const
    {
        // namespace_ is already sanitized; topic may contain path separators.
        // compose_shm_name applies platform name limits.
        return compose_shm_name(namespace_,
                                sanitize_shm_component(topic, "topic"));
    }

    std::string Node::make_broadcast_name(char const* channel) const
    {
        return compose_shm_name(namespace_,
            "broadcast_" + sanitize_shm_component(channel, "channel"));
    }

    std::string Node::make_mailbox_name(char const* owner, char const* tag) const
    {
        return compose_shm_name(namespace_,
            sanitize_shm_component(owner, "mailbox owner") + "_mbx_"
            + sanitize_shm_component(tag, "mailbox tag"));
    }

    // Raw per-call components disambiguate colliding sanitized names; the
    // leading kind tag keeps the three channel kinds in disjoint domains.

    uint64_t Node::topic_identity(char const* topic) const
    {
        uint64_t identity = identity_chain("topic", hash::FNV1A_64_OFFSET_BASIS);
        identity = identity_chain(namespace_, identity);
        return identity_chain(topic, identity);
    }

    uint64_t Node::broadcast_identity(char const* channel) const
    {
        uint64_t identity = identity_chain("broadcast", hash::FNV1A_64_OFFSET_BASIS);
        identity = identity_chain(namespace_, identity);
        return identity_chain(channel, identity);
    }

    uint64_t Node::mailbox_identity(char const* owner, char const* tag) const
    {
        // Match the owner's sanitized Node name even when the sender spells it differently.
        uint64_t identity = identity_chain("mailbox", hash::FNV1A_64_OFFSET_BASIS);
        identity = identity_chain(namespace_, identity);
        identity = identity_chain(sanitize_shm_component(owner, "mailbox owner"), identity);
        return identity_chain(tag, identity);
    }

    SharedRegion* Node::find_region(std::string const& shm_name)
    {
        auto it = regions_.find(shm_name);
        if (it == regions_.end())
        {
            return nullptr;
        }
        return &it->second;
    }

    SharedRegion const* Node::find_region(std::string const& shm_name) const
    {
        auto it = regions_.find(shm_name);
        if (it == regions_.end())
        {
            return nullptr;
        }
        return &it->second;
    }
}
