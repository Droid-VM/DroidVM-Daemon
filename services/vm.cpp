// SPDX-License-Identifier: GPL-3.0-or-later
#include "vm.h"
#include "host_preferences.h"
#include "usb_acm.h"
#include "store/network_config.h"
#include "store/vm_config.h"
#include "store/vm_ownership.h"
#include "vm/boot_plan.h"
#include "vm/command_common.h"
#include "vm/nic.h"
#include "vm/qemu_pflash.h"
#include <algorithm>
#include <bit>
#include <regex>
#include <set>
#include "common/fd.h"
#include <fcntl.h>
#include <unistd.h>
#include <array>
#include <memory>
#include <exception>
#include <shared_mutex>

namespace droidvm {
namespace {
void access(const CallContext& caller) {
    if (!caller.authenticated) throw ServiceError(ErrorCode::unauthenticated, "Authentication required");
    if (!caller.administrator || caller.principal.empty()) throw ServiceError(ErrorCode::permission_denied, "Administrator permission required");
}
// The daemon data root: the directory holding files/ (persistent state),
// cache/ and run/.
std::string data_root(const vm::RuntimeContext& context) {
    vm::HostFacts host;
    host.data_dir = context.data_dir;
    return vm::command::data_dir(host);
}
constexpr std::array state_names{"STOPPED", "STARTING", "RUNNING", "SUSPENDED", "STOPPING", "REBOOTING"};
std::string read_file(int directory, const char* name) {
    Fd file(openat(directory, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (file.get() < 0) throw std::runtime_error(errno == ENOENT ? "absent" : "open failed");
    std::string result;
    char buffer[65536];
    for (;;) {
        const auto count = read(file.get(), buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::runtime_error("read failed");
        if (!count) return result;
        result.append(buffer, static_cast<size_t>(count));
        if (result.size() > (16u << 20)) throw std::runtime_error("file exceeds budget");
    }
}
// org.json rejects duplicate keys; the app's file is never repaired here.
Json::Value parse_strict(const std::string& text) {
    Json::CharReaderBuilder builder;
    builder["rejectDupKeys"] = true; builder["allowComments"] = false; builder["failIfExtra"] = true;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Json::Value value;
    std::string error;
    if (!reader->parse(text.data(), text.data() + text.size(), &value, &error) || !value.isObject())
        throw std::runtime_error("invalid JSON");
    return value;
}
}
struct VmService::ManagedLifetime {
    mutable std::shared_mutex mutex;
    VmService* owner = nullptr;
};
struct VmService::ManagedClaim {};
VmService::ManagedVm::ManagedVm(std::shared_ptr<ManagedLifetime> lifetime,
        std::shared_ptr<ManagedClaim> claim, std::shared_ptr<vm::VmRuntime> target)
    : lifetime_(std::move(lifetime)), target_(std::move(target)), claim_(std::move(claim)) {}
std::shared_ptr<vm::VmRuntime> VmService::ManagedVm::runtime() const {
    std::shared_lock lifetime(lifetime_->mutex);
    auto* owner = lifetime_->owner;
    if (!owner) throw ServiceError(ErrorCode::unavailable, "VM service is unavailable");
    std::lock_guard lock(owner->mutex_);
    const auto* entry = owner->find(target_->id());
    if (!entry || !entry->managed || entry->vm != target_)
        throw ServiceError(ErrorCode::not_found, "Managed VM is no longer registered");
    return target_;
}
void VmService::ManagedVm::remove(std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero())
        throw ServiceError(ErrorCode::invalid_argument, "VM cleanup timeout cannot be negative");
    std::shared_lock lifetime(lifetime_->mutex);
    auto* owner = lifetime_->owner;
    if (!owner) throw ServiceError(ErrorCode::unavailable, "VM service is unavailable");
    owner->remove_managed(target_, timeout);
}
VmService::VmService(vm::RuntimeContext context, HostPreferencesService* preferences, UsbAcmService* acm_preferences, HostPreferencesService* disk_defaults)
    : context_(std::move(context)), preferences_(preferences), acm_preferences_(acm_preferences), disk_defaults_(disk_defaults), managed_lifetime_(std::make_shared<ManagedLifetime>()) {
    managed_lifetime_->owner = this;
    auto flag = shutting_down_;
    auto outer = context_.shutting_down;
    context_.shutting_down = [flag, outer] { return flag->load() || outer(); };
    // KEY_OPTIMIZE_SDCARD through DataItem.optBoolean: only a boolean counts.
    context_.optimize_sdcard = [this] {
        if (preferences_) return preferences_->values()["optimize_sdcard"].asBool();
        std::lock_guard lock(app_mutex_);
        const auto& value = config::member(app_config_, "optimize_sdcard");
        return value.isBool() ? value.asBool() : true;
    };
    context_.hugepage_auto_reserve = [this] {
        if (preferences_) return preferences_->values()["vm_hugepage_auto_reserve"].asBool();
        std::lock_guard lock(app_mutex_);
        const auto& value = config::member(app_config_, "vm_hugepage_auto_reserve");
        return value.isBool() ? value.asBool() : true;
    };
    context_.app_config = [this] { return app_config(); };
}
VmService::VmService(int files_directory, vm::RuntimeContext context, HostPreferencesService* preferences, UsbAcmService* acm_preferences, HostPreferencesService* disk_defaults)
    : VmService(std::move(context), preferences, acm_preferences, disk_defaults) {
    config::require_legacy_vm_config(files_directory, context_.owner);
    try {
        const auto document = parse_strict(read_file(files_directory, "vms.json"));
        const auto& rows = config::member(document, "vms");
        if (!rows.isNull() && !rows.isArray()) throw std::runtime_error("vms is not an array");
        for (const auto& row : rows) {
            if (!row.isObject()) throw std::runtime_error("entry is not an object");
            if (row.isMember("state")) {
                // VMInstance validates a persisted state; a restarted daemon
                // never adopts a running process, so the entry is stopped.
                bool known = false;
                for (const auto* name : state_names) known = known || row["state"] == name;
                if (!known) throw std::runtime_error("invalid state");
            }
            auto config = config::migrate_vm(row);
            add(config::uuid(config), std::move(config));
        }
        loaded_ = entries_.size();
    } catch (const std::exception& error) {
        entries_.clear(); loaded_ = 0; load_error_ = error.what();
    }
}
VmService::~VmService() {
    {
        // Drain handle calls before invalidating their route back into the service.
        std::unique_lock lifetime(managed_lifetime_->mutex);
        managed_lifetime_->owner = nullptr;
    }
    try { stop_all(); } catch (...) {}
}
std::optional<std::string> VmService::canonical(const std::string& id) {
    Json::Value value;
    value["id"] = id;
    try { return config::uuid(value); } catch (const std::invalid_argument&) { return {}; }
}
const VmService::Entry* VmService::find(const std::string& id) const {
    const auto key = canonical(id);
    if (!key) return nullptr;
    for (const auto& entry : entries_) if (entry.id == *key) return &entry;
    return nullptr;
}
void VmService::add(const std::string& id, Json::Value config, bool managed,
        std::shared_ptr<const void> reservation, std::weak_ptr<ManagedClaim> claim) {
    const auto& name = config::member(config, "name");
    // IllegalArgumentException in DataStore.add: never a legacy business message.
    if (!name.isString()) throw ServiceError(ErrorCode::invalid_argument, "Config name cannot be null");
    for (const auto& other : entries_) {
        if (other.id == id) throw ServiceError(ErrorCode::invalid_argument, "Config ID already exists: " + id);
        if (config::member(other.vm->config(), "name") == name) throw ServiceError(ErrorCode::invalid_argument, "Config name already exists: " + name.asString());
    }
    auto context = context_;
    // VmRuntime validates the narrow rescue profile and isolates every console
    // sink/callback. A user-supplied JSON flag cannot select this runtime mode.
    if (managed) context.private_console = true;
    auto runtime = std::make_shared<vm::VmRuntime>(id, config, context);
    entries_.push_back({id, std::move(reservation), std::move(runtime), std::move(config),
        managed, managed, std::move(claim)});
}
class VmService::ConfigUpdate final : public VmConfigService::Commit {
public:
    ConfigUpdate(VmService& owner, const Json::Value& document, const std::set<std::string>& disk_affected)
        : owner_(owner), lock_(owner.mutex_) {
        if (owner.shutting_down_->load()) throw ServiceError(ErrorCode::unavailable, "VM service is shutting down");
        if (!owner.config_managed_ && !owner.entries_.empty())
            throw ServiceError(ErrorCode::conflict, "Persistent VM configuration must attach before loading legacy inventory");
        const auto& rows = document["vms"];
        if (!rows.isArray()) throw ServiceError(ErrorCode::invalid_argument, "A complete VM configuration list is required");
        std::map<std::string, const Json::Value*> definitions;
        std::set<std::string> names;
        for (const auto& row : rows) {
            const auto id = config::uuid(row);
            const auto& name = config::member(row, "name");
            if (!name.isString() || !names.insert(name.asString()).second || !definitions.emplace(id, &row).second)
                throw ServiceError(ErrorCode::invalid_argument, "Duplicate or invalid VM definition");
        }
        // Freeze every changed/deleted instance before preparing replacements.
        // Unchanged VMs keep their runtime unless their disk family changed.
        leases_.reserve(owner.entries_.size());
        for (const auto& entry : owner.entries_) {
            if (entry.temporary) {
                if (definitions.contains(entry.id))
                    throw ServiceError(ErrorCode::conflict, "VM " + entry.id + " is a temporary VM");
                if (names.contains(config::member(entry.definition, "name").asString()))
                    throw ServiceError(ErrorCode::conflict, "VM name is used by a temporary VM");
                continue;
            }
            const auto found = definitions.find(entry.id);
            if (found != definitions.end() && *found->second == entry.definition && !disk_affected.contains(entry.id)) continue;
            auto lease = entry.vm->try_edit();
            if (!lease) throw ServiceError(ErrorCode::conflict, "VM " + entry.id + " is busy; cannot save configuration");
            leases_.push_back(std::move(lease));
        }
        entries_.reserve(rows.size());
        for (const auto& row : rows) {
            const auto id = config::uuid(row);
            const auto* previous = owner.find(id);
            if (previous && previous->definition == row && !disk_affected.contains(id)) entries_.push_back(*previous);
            else entries_.push_back({id, {}, std::make_shared<vm::VmRuntime>(id, row, owner.context_), row});
        }
        for (const auto& entry : owner.entries_) if (entry.temporary) entries_.push_back(entry);
    }
    void commit() noexcept override {
        if (committed_) return;
        for (auto& lease : leases_) lease.retire();
        // VM ids that disappeared from the persistent inventory lose their
        // staged QEMU UEFI vars images with them.
        try {
            for (const auto& old : owner_.entries_) {
                if (old.temporary) continue;
                const bool kept = std::any_of(entries_.begin(), entries_.end(),
                    [&](const Entry& next) { return next.id == old.id; });
                if (!kept) vm::remove_qemu_pflash_vars(data_root(owner_.context_), old.id);
            }
        } catch (...) {}
        owner_.entries_.swap(entries_);
        owner_.config_managed_ = true;
        committed_ = true;
    }
private:
    VmService& owner_;
    std::unique_lock<std::mutex> lock_;
    std::vector<Entry> entries_;
    std::vector<vm::VmRuntime::StoppedLease> leases_;
    bool committed_ = false;
};
std::unique_ptr<VmConfigService::Commit> VmService::prepare_config(const Json::Value& document,
        const std::set<std::string>& disk_affected) {
    return std::make_unique<ConfigUpdate>(*this, document, disk_affected);
}
void VmService::require_legacy_writer() const {
    if (config_managed_) throw ServiceError(ErrorCode::conflict, "VM configuration requires a revisioned persistent update");
}
Json::Value VmService::list(const CallContext& caller) const {
    access(caller);
    auto admission = ConfigurationGate::enter(context_.configuration_gate);
    std::lock_guard lock(mutex_);
    Json::Value rows(Json::arrayValue);
    for (const auto& entry : entries_) {
        if (entry.managed) continue;
        rows.append(entry.vm->snapshot());
    }
    return rows;
}
Json::Value VmService::get(const CallContext& caller, const std::string& id) const {
    access(caller);
    auto admission = ConfigurationGate::enter(context_.configuration_gate);
    return runtime(caller, id)->config();
}
bool VmService::exists(const CallContext& caller, const std::string& id) const {
    access(caller);
    std::lock_guard lock(mutex_);
    const auto* entry = find(id);
    return entry && !entry->managed;
}
VmState VmService::state(const CallContext& caller, const std::string& id) const { return runtime(caller, id)->state(); }
std::shared_ptr<vm::VmRuntime> VmService::runtime(const CallContext& caller, const std::string& id) const {
    access(caller);
    std::lock_guard lock(mutex_);
    const auto* entry = find(id);
    if (!entry || entry->managed) throw ServiceError(ErrorCode::not_found, "VM not found: " + id);
    return entry->vm;
}
bool VmService::start_configured(const CallContext& caller, const std::string& id,
        const Json::Value& expected, const Json::Value& overrides, std::optional<std::string> boot_entry, std::optional<bool> clear_logs,
        std::optional<vm::Observation> observed) {
    access(caller);
    std::shared_ptr<vm::VmRuntime> target;
    {
        std::lock_guard lock(mutex_);
        const auto* entry = find(id);
        if (!entry || entry->managed) throw ServiceError(ErrorCode::not_found, "VM not found: " + id);
        if (!config_managed_) throw ServiceError(ErrorCode::unavailable, "Persistent VM configuration is not attached");
        if (entry->definition != expected)
            throw ServiceError(ErrorCode::conflict, "VM configuration changed; reload before starting");
        target = entry->vm;
    }
    // Never hold inventory across lifecycle/network callbacks. If a writer won
    // after the comparison, its stopped lease retires target and start refuses.
    // If start wins, the writer cannot acquire the stopped lease and must fail.
    try {
        if (target->start(std::move(boot_entry), overrides, clear_logs_before_start(clear_logs), std::move(observed))) return true;
    } catch (const std::invalid_argument& error) { throw ServiceError(ErrorCode::invalid_argument, error.what()); }
    // A refused validation has a cause the user can act on (register the disk, start it
    // read-only); the caller's generic "not admitted; reload" would send them in circles.
    if (auto reason = target->start_refusal(); !reason.empty())
        throw ServiceError(ErrorCode::invalid_argument, "Cannot start VM: " + reason);
    return false;
}
std::string VmService::create(const CallContext& caller, Json::Value value) {
    access(caller);
    auto config = config::migrate_vm(std::move(value));
    const auto id = config::uuid(config); // invalid_argument: legacy internal error
    const bool temporary = config::member(config, "temporary").isBool() && config["temporary"].asBool();
    std::lock_guard lock(mutex_);
    // A temporary VM never enters the persistent configuration, so the owner
    // admits it; it disappears with the daemon.
    if (!temporary) require_legacy_writer();
    for (const auto& entry : entries_) if (entry.id == id) throw ServiceError(ErrorCode::conflict, "VM " + id + " already exists");
    config["id"] = id;
    add(id, std::move(config));
    entries_.back().temporary = temporary && config_managed_;
    return id;
}
std::unique_ptr<VmService::ManagedVm> VmService::create_managed(Json::Value value,
        std::shared_ptr<const void> reservation) {
    auto admission = ConfigurationGate::enter(context_.configuration_gate);
    auto config = config::migrate_vm(std::move(value));
    const auto id = config::uuid(config);
    config["id"] = id;
    config["temporary"] = true;
    config["auto_up"] = false;
    // Allocate the capability before publication so allocation failure cannot
    // leave an unclaimed inventory entry behind.
    auto owner = std::unique_ptr<ManagedVm>(
        new ManagedVm(managed_lifetime_, std::make_shared<ManagedClaim>(), {}));
    std::lock_guard lock(mutex_);
    if (shutting_down_->load())
        throw ServiceError(ErrorCode::unavailable, "VM service is shutting down");
    if (find(id)) throw ServiceError(ErrorCode::conflict, "VM " + id + " already exists");
    // Keep the parameter's reference until after mutex_ unlocks, including if
    // runtime validation or a duplicate name rejects creation.
    add(id, std::move(config), true, reservation, owner->claim_);
    owner->target_ = entries_.back().vm;
    return owner;
}
std::vector<std::string> VmService::pending_orphaned_managed() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> pending;
    for (const auto& entry : entries_)
        if (entry.managed && entry.managed_claim.expired()) pending.push_back(entry.id);
    return pending;
}
std::vector<std::string> VmService::recover_managed(std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero())
        throw ServiceError(ErrorCode::invalid_argument, "VM cleanup timeout cannot be negative");
    std::vector<std::shared_ptr<vm::VmRuntime>> targets;
    {
        std::lock_guard lock(mutex_);
        for (const auto& entry : entries_)
            if (entry.managed && entry.managed_claim.expired()) targets.push_back(entry.vm);
    }
    // An expired claim cannot be revived or looked up by ID. Recovery therefore
    // never stops a runner that still owns its capability, even after unlocking.
    // Removal checks runtime identity so a concurrent recovery cannot affect a
    // later incarnation with the same ID.
    for (const auto& target : targets) {
        try { remove_managed(target, timeout); }
        catch (...) { /* Keep its private registration for the next retry. */ }
    }
    return pending_orphaned_managed();
}
void VmService::remove_managed(const std::shared_ptr<vm::VmRuntime>& target,
        std::chrono::milliseconds timeout) {
    {
        std::lock_guard lock(mutex_);
        const auto* entry = find(target->id());
        if (!entry || entry->vm != target) return;
        if (!entry->managed) throw ServiceError(ErrorCode::permission_denied, "Managed VM ownership required");
    }
    // Shutdown may time out without throwing. Only a stopped lease proves that
    // the process and its worker have left, and excludes a stale owner start.
    target->shutdown(timeout);
    std::shared_ptr<const void> released;
    {
        std::lock_guard lock(mutex_);
        const auto* entry = find(target->id());
        if (!entry || entry->vm != target) return;
        auto edit = target->try_edit();
        if (!edit) throw ServiceError(ErrorCode::unavailable, "Managed VM cleanup is incomplete");
        edit.retire();
        released = entry->reservation;
        std::erase_if(entries_, [&](const Entry& row) { return row.vm == target; });
    }
    // Reservation teardown may enter ConfigurationService; never call it while
    // holding inventory or runtime lifecycle locks.
    released.reset();
    // The VM is gone from the inventory: its staged UEFI vars image goes too.
    vm::remove_qemu_pflash_vars(data_root(context_), target->id());
}
std::string VmService::modify(const CallContext& caller, Json::Value value) {
    access(caller);
    auto config = config::migrate_vm(std::move(value));
    const auto id = config::uuid(config);
    std::lock_guard lock(mutex_);
    if (const auto* entry = find(id); entry && entry->managed)
        throw ServiceError(ErrorCode::not_found, "VM " + id + " not found");
    require_legacy_writer();
    auto at = entries_.begin();
    while (at != entries_.end() && at->id != id) ++at;
    if (at == entries_.end()) throw ServiceError(ErrorCode::not_found, "VM " + id + " not found");
    auto edit = at->vm->try_edit();
    if (!edit) throw ServiceError(ErrorCode::conflict, "VM " + id + " is not stopped, cannot modify");
    config["id"] = id;
    // removeById + add re-appends a rebuilt instance. Unlike the legacy store,
    // a rejected duplicate name restores the previous entry in place.
    const auto index = at - entries_.begin();
    auto previous = std::move(*at);
    entries_.erase(at);
    try { add(id, std::move(config)); }
    catch (...) { entries_.insert(entries_.begin() + index, std::move(previous)); throw; }
    edit.retire();
    return id;
}
bool VmService::remove(const CallContext& caller, const std::string& id) {
    access(caller);
    std::shared_ptr<vm::VmRuntime> target;
    {
        std::lock_guard lock(mutex_);
        const auto* entry = find(id);
        if (entry && entry->managed) return false;
        if (!entry || !entry->temporary) require_legacy_writer();
        if (!entry) return false;
        target = entry->vm;
    }
    // The legacy check stops the VM and then reports the successful stop as
    // a failure (inverted condition); here a failed stop is the failure.
    if (target->state() != VmState::stopped) {
        if (!target->stop() && target->state() != VmState::stopped) throw ServiceError(ErrorCode::unavailable, "Failed to stop VM: " + id);
        target->shutdown();
        if (target->state() != VmState::stopped) throw ServiceError(ErrorCode::unavailable, "Failed to stop VM: " + id);
    }
    std::lock_guard lock(mutex_);
    // A start may have acquired a reference before removal, or raced the stop
    // above. Never remove an instance whose lifecycle cannot be frozen now.
    auto edit = target->try_edit();
    if (!edit) {
        // Another remover/modify may already have retired precisely this object.
        for (const auto& entry : entries_) if (entry.vm == target)
            throw ServiceError(ErrorCode::conflict, "VM changed while being deleted: " + id);
        return true;
    }
    edit.retire();
    std::erase_if(entries_, [&](const Entry& entry) { return entry.vm == target; });
    vm::remove_qemu_pflash_vars(data_root(context_), target->id());
    return true;
}
std::map<int, network::DhcpStatics> VmService::statics(const Json::Value& network) const {
    std::map<int, network::DhcpStatics> result;
    const auto& vlans = config::member(config::member(network, "l3"), "vlans");
    if (!vlans.isArray()) return result;
    static const std::regex mac_pattern("([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}");
    const auto id = config::uuid(network);
    std::lock_guard lock(mutex_);
    for (const auto& vlan : vlans) {
        if (!vlan.isObject()) continue;
        const int vid = std::bit_cast<int32_t>(static_cast<uint32_t>(config::integer(vlan, "vlan_id")));
        auto& statics = result[vid];
        const auto& ipv4 = config::member(vlan, "ipv4");
        const auto& ipv6 = config::member(vlan, "ipv6");
        const bool dhcp4 = !config::string(ipv4, "cidr").empty() && config::boolean(config::member(ipv4, "dhcp"), "enabled");
        const bool dhcp6 = (config::string(ipv6, "source") == "dhcp_pd" || !config::string(ipv6, "cidr").empty()) &&
            config::boolean(config::member(ipv6, "dhcp"), "enabled");
        for (const auto& entry : entries_) {
            if (entry.managed) continue;
            const auto config = entry.vm->config();
            const auto& nics = config::member(config, "networks");
            if (!nics.isArray()) continue;
            for (Json::ArrayIndex i = 0; i < nics.size(); ++i) {
                auto nic = nics[i];
                const auto mac = config::string(nic, "mac_address");
                if (config::string(nic, "network_id") != id || mac.empty()) continue;
                const auto* nic_vlan = vm::nic_dhcp_vlan(nic, network);
                if (!nic_vlan || std::bit_cast<int32_t>(static_cast<uint32_t>(config::integer(*nic_vlan, "vlan_id"))) != vid) continue;
                // bridgedhcp refuses a malformed binding; the legacy push logged it per VM.
                if (!std::regex_match(mac, mac_pattern)) continue;
                for (const bool v6 : {false, true}) {
                    const auto& lease = config::member(nic, v6 ? "dhcp6_lease" : "dhcp4_lease");
                    if (!config::boolean(lease, "enabled") || !(v6 ? dhcp6 : dhcp4)) continue;
                    const auto offset = config::integer(lease, "offset", 64);
                    if (offset <= 0) continue;
                    Json::Value row;
                    row["id"] = entry.id + "-" + std::to_string(i);
                    row["mac"] = mac;
                    row["offset"] = Json::Int64(offset);
                    (v6 ? statics.ipv6 : statics.ipv4).append(std::move(row));
                }
            }
        }
    }
    return result;
}
std::string VmService::running_vm_using(const std::string& network) const {
    std::lock_guard lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.managed) continue;
        if (entry.vm->state() == VmState::stopped) continue;
        const auto config = entry.vm->config();
        const auto& nics = config::member(config, "networks");
        if (nics.isArray()) for (const auto& nic : nics)
            if (config::string(nic, "network_id") == network) return config::string(config, "name");
    }
    return {};
}
std::vector<std::string> VmService::busy_vms_using(const std::string& network) const {
    std::vector<std::string> names;
    std::lock_guard lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.managed) continue;
        const auto config = entry.vm->config();
        const auto& nics = config::member(config, "networks");
        if (!nics.isArray()) continue;
        for (const auto& nic : nics) if (config::string(nic, "network_id") == network) {
            if (entry.vm->state() != VmState::stopped) names.push_back(config::string(config, "name"));
            break;
        }
    }
    return names;
}
void VmService::drop_network(const std::string& network) {
    std::lock_guard lock(mutex_);
    require_legacy_writer();
    if (shutting_down_->load()) throw ServiceError(ErrorCode::unavailable, "VM service is shutting down");
    // Freeze every affected VM before publishing anything. A previous runtime
    // lookup must not be able to start with a NIC removed by this operation.
    auto next = entries_;
    std::vector<vm::VmRuntime::StoppedLease> leases;
    leases.reserve(entries_.size());
    for (auto& entry : next) {
        if (entry.managed) continue;
        auto config = entry.definition;
        const auto& nics = config::member(config, "networks");
        if (!nics.isArray()) continue;
        Json::Value kept(Json::arrayValue);
        for (const auto& nic : nics) if (config::string(nic, "network_id") != network) kept.append(nic);
        if (kept.size() == nics.size()) continue;
        auto lease = entry.vm->try_edit();
        if (!lease) throw ServiceError(ErrorCode::conflict, "VM " + entry.id + " is busy; cannot remove network");
        leases.push_back(std::move(lease));
        config["networks"] = std::move(kept);
        entry.vm = std::make_shared<vm::VmRuntime>(entry.id, config, context_);
        entry.definition = std::move(config);
    }
    for (auto& lease : leases) lease.retire();
    entries_.swap(next);
}
Json::Value VmService::vm_by_tap(const std::string& tap) const {
    std::lock_guard lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.managed) continue;
        if (entry.vm->state() == VmState::stopped) continue;
        const auto config = entry.vm->config();
        const auto& nics = config::member(config, "networks");
        if (!nics.isArray()) continue;
        for (const auto& nic : nics) if (config::string(nic, "tap_name") == tap) {
            Json::Value found;
            found["vm_id"] = entry.id; found["vm_name"] = config::string(config, "name");
            return found;
        }
    }
    return {};
}
void VmService::auto_up_async() {
    std::lock_guard lock(sweep_mutex_);
    if (shutting_down_->load() || sweep_.joinable()) return;
    sweep_ = std::thread(&VmService::auto_up, this);
}
void VmService::auto_up() {
    std::vector<std::shared_ptr<vm::VmRuntime>> pending;
    {
        std::lock_guard lock(mutex_);
        for (const auto& entry : entries_)
            if (!entry.managed && config::boolean(entry.vm->config(), "auto_up") && entry.vm->state() == VmState::stopped)
                pending.push_back(entry.vm);
    }
    for (const auto& target : pending) {
        if (shutting_down_->load()) {
            context_.warn("the daemon is going down; abandoning the rest of the auto-start sweep");
            return;
        }
        if (target->state() != VmState::stopped) continue;
        try {
            if (!target->start({}, {}, clear_logs_before_start()))
                context_.warn("Failed to auto-start VM " + config::string(target->config(), "name") + " [" + target->id() + "]");
        } catch (const std::exception& error) {
            context_.warn("Failed to auto-start VM " + target->id() + ": " + error.what());
        }
    }
}
Json::Value VmService::boot_scan(const CallContext& caller, const std::string& image) const {
    access(caller);
    return vm::scan_boot_entries(context_.lbx, image);
}
void VmService::set_app_config(const CallContext& caller, Json::Value value) {
    access(caller);
    if (!value.isObject()) throw std::invalid_argument("config is not an object");
    if (preferences_) {
        const auto shared = preferences_->sync_legacy(caller, value)["values"];
        for (const auto& key : shared.getMemberNames()) value[key] = shared[key];
    }
    if (acm_preferences_) {
        const auto shared = acm_preferences_->sync_legacy(caller, value)["desired"];
        value[vm::acm_enable_key] = shared["enabled"];
        value[vm::acm_ports_key] = shared["ports"];
    }
    if (disk_defaults_) {
        const auto shared = disk_defaults_->sync_legacy(caller, value)["values"];
        value["vm_optimize_compression"] = shared["optimizeCompression"];
        std::string csv;
        for (const auto& cpu : shared["qemuImgCpus"]) {
            if (!csv.empty()) csv += ',';
            csv += std::to_string(cpu.asInt());
        }
        value["qemu_img_cpu_affinity"] = csv;
    }
    {
        std::lock_guard lock(app_mutex_);
        app_config_ = value;
    }
    // The ACM pool is standing state driven by this config; failures only log.
    if (context_.acm && !acm_preferences_) context_.acm->apply_config(value);
}
Json::Value VmService::app_config() const {
    Json::Value result;
    { std::lock_guard lock(app_mutex_); result = app_config_; }
    if (preferences_) {
        const auto shared = preferences_->values();
        for (const auto& key : shared.getMemberNames()) result[key] = shared[key];
    }
    return result;
}
bool VmService::clear_logs_before_start(std::optional<bool> override) const {
    if (preferences_) {
        const auto shared = preferences_->values();
        return override ? *override : shared["vm_clear_logs_before_start"].asBool();
    }
    if (override) return *override;
    std::lock_guard lock(app_mutex_);
    const auto& value = config::member(app_config_, "vm_clear_logs_before_start");
    return value.isBool() && value.asBool();
}
void VmService::stop_all() {
    shutting_down_->store(true);
    {
        // The sweep reads the flag before each start; one inside start() finishes its handoff.
        std::lock_guard lock(sweep_mutex_);
        if (sweep_.joinable() && sweep_.get_id() != std::this_thread::get_id()) sweep_.join();
    }
    std::vector<std::shared_ptr<vm::VmRuntime>> targets;
    { std::lock_guard lock(mutex_); for (const auto& entry : entries_) targets.push_back(entry.vm); }
    std::exception_ptr failure;
    for (auto& target : targets) {
        try { if (target->state() != VmState::stopped) target->stop(); }
        catch (...) { if (!failure) failure = std::current_exception(); }
    }
    for (auto& target : targets) {
        try { target->shutdown(); }
        catch (...) { if (!failure) failure = std::current_exception(); }
    }
    std::vector<std::shared_ptr<const void>> released;
    {
        std::lock_guard lock(mutex_);
        released.reserve(entries_.size());
        for (auto at = entries_.begin(); at != entries_.end();) {
            if (at->managed) {
                auto edit = at->vm->try_edit();
                if (!edit) {
                    // Keep the owner, runtime and disk reservation together until
                    // a later stop_all/remove can prove complete shutdown.
                    if (!failure) failure = std::make_exception_ptr(
                        ServiceError(ErrorCode::unavailable, "Managed VM cleanup is incomplete"));
                    ++at;
                    continue;
                }
                edit.retire();
                released.push_back(at->reservation);
            }
            // Preserve legacy clear semantics for ordinary inventory entries.
            at = entries_.erase(at);
        }
    }
    released.clear();
    if (failure) std::rethrow_exception(failure);
}
}
