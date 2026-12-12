// InventorySync: shares inventory, armour, offhand, the selected hotbar slot, ender chest and experience between linked
// LeviLamina servers through a shared folder. See README.md.
//
// - Joining: the hook on LevelStorage::loadServerPlayerData puts the newest shared data into the data BDS just read
//   from its own world, before the player is built, claims that version atomically, and takes ownership of the record.
// - While here: saved every saveSeconds (crash safety), ownership kept (never overwriting if another server took over
//   after a long freeze).
// - Leaving (quit, kick, transfer to another server): saved and released at once (owner ""). If the player leaves
//   before first-join items were applied, the record is released unchanged instead of being overwritten with empty data.
// - A record still owned by another server that is alive (it has not saved yet) is not taken: the player is asked to
//   join again in a few seconds. If that server stopped, the last save is used.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "ll/api/event/EventBus.h"
#include "ll/api/event/ListenerBase.h"
#include "ll/api/event/command/ExecuteCommandEvent.h"
#include "ll/api/event/player/PlayerDisconnectEvent.h"
#include "ll/api/event/player/PlayerJoinEvent.h"
#include "ll/api/event/server/ServerStoppingEvent.h"
#include "ll/api/event/world/ServerLevelTickEvent.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/Bedrock.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/storage/LevelStorage.h"

#include "mod/LiveItems.h"
#include "mod/Messages.h"
#include "mod/PlayerData.h"
#include "mod/Store.h"

namespace inventory_sync {

namespace {
std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace

class InventorySyncMod {
public:
    static InventorySyncMod& getInstance() {
        static auto* instance = new InventorySyncMod;
        return *instance;
    }
    InventorySyncMod() : mSelf(*ll::mod::NativeMod::current()) {}
    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();

    std::unique_ptr<CompoundTag> onLoad(Player const& client, std::unique_ptr<CompoundTag> tag);

private:
    enum class BlockReason { Busy, Error };

    struct Config {
        std::string server;
        std::string store            = "../../../.inventory-sync";
        std::string language         = "en";
        std::string kickMessage;     // "" = the built-in text in `language`
        int         saveSeconds      = 60;
        int         aliveTimeoutSecs = 30;
        int         keepHistory      = 20;
    };

    template <class... Args>
    std::string say(Msg msg, Args&&... args) const {
        return fmt::format(fmt::runtime(text(mLang, msg)), std::forward<Args>(args)...);
    }

    void        onJoin(Player& player);
    void        onLeave(Player& player);
    void        onTick();
    bool        saveOwned(Player& player, bool release);
    bool        releaseUnchanged(std::string const& uuid);
    void        releaseAll();
    static bool isStopCommand(std::string_view command);
    bool        readConfig();

    ll::mod::NativeMod&                                 mSelf;
    Config                                              mConfig;
    Lang                                                mLang = Lang::En;
    std::unique_ptr<Store>                              mStore;
    std::unordered_map<std::string, std::uint64_t>      mOwned;      // uuid -> version last written by this server
    std::unordered_map<std::string, BlockReason>        mBlocked;    // uuid -> why the player may not stay
    std::unordered_map<std::string, std::string>        mPending;    // uuid -> shared NBT to apply after joining
    std::set<std::string>                               mNew;        // uuids without any record yet (claim 0 held)
    std::set<std::string>                               mUnreleased; // left before mPending applied, release retry
    ll::event::ListenerPtr                              mJoin, mLeave, mTick, mStopCommand, mStopping;
    std::uint64_t                                       mTicks = 0;
};

} // namespace inventory_sync

// ------------------------------------------------------------------ the load hook

LL_TYPE_INSTANCE_HOOK(
    InventorySyncLoadPlayerHook,
    ll::memory::HookPriority::Normal,
    LevelStorage,
    &LevelStorage::loadServerPlayerData,
    std::unique_ptr<CompoundTag>,
    Player const& client,
    bool          isXboxLive
) {
    auto tag = origin(client, isXboxLive);
    return inventory_sync::InventorySyncMod::getInstance().onLoad(client, std::move(tag));
}

namespace inventory_sync {

bool InventorySyncMod::readConfig() {
    auto file = getSelf().getModDir() / "config.json";
    auto& log = getSelf().getLogger();
    if (!std::filesystem::exists(file)) {
        nlohmann::json j{
            {"server", ""},
            {"store", mConfig.store},
            {"language", mConfig.language},
            {"kickMessage", ""},
            {"saveSeconds", mConfig.saveSeconds},
            {"aliveTimeoutSeconds", mConfig.aliveTimeoutSecs},
            {"keepHistory", mConfig.keepHistory}
        };
        std::ofstream(file) << j.dump(2) << "\n";
        log.warn("{}", say(Msg::ConfigCreated));
        return false;
    }
    try {
        std::ifstream in(file);
        auto          j          = nlohmann::json::parse(in);
        mConfig.server           = j.value("server", "");
        mConfig.store            = j.value("store", mConfig.store);
        mConfig.language         = j.value("language", mConfig.language);
        mConfig.kickMessage      = j.value("kickMessage", "");
        mConfig.saveSeconds      = std::max(10, j.value("saveSeconds", mConfig.saveSeconds));
        mConfig.aliveTimeoutSecs = std::max(10, j.value("aliveTimeoutSeconds", mConfig.aliveTimeoutSecs));
        mConfig.keepHistory      = std::max(0, j.value("keepHistory", mConfig.keepHistory));
        mLang                    = parseLang(mConfig.language);
    } catch (std::exception const& e) {
        log.error("{}", say(Msg::ConfigBroken, e.what()));
        return false;
    }
    if (mConfig.server.empty()) {
        log.warn("{}", say(Msg::ServerEmpty));
        return false;
    }
    return true;
}

bool InventorySyncMod::load() {
    if (!readConfig()) return true; // loaded but inactive
    try {
        std::filesystem::path dir = mConfig.store;
        if (dir.is_relative()) dir = getSelf().getModDir() / dir;
        mStore = std::make_unique<Store>(std::filesystem::weakly_canonical(dir), mConfig.server, mConfig.keepHistory);
    } catch (std::exception const& e) {
        getSelf().getLogger().error("{}", say(Msg::StoreUnusable, e.what()));
        return true;
    }
    InventorySyncLoadPlayerHook::hook();
    getSelf().getLogger().info("{}", say(Msg::Sharing, mConfig.server, mStore->dir().string()));
    return true;
}

bool InventorySyncMod::enable() {
    if (!mStore) return true;
    auto& bus = ll::event::EventBus::getInstance();
    mJoin = bus.emplaceListener<ll::event::PlayerJoinEvent>([this](ll::event::PlayerJoinEvent& e) { onJoin(e.self()); });
    mLeave = bus.emplaceListener<ll::event::PlayerDisconnectEvent>([this](ll::event::PlayerDisconnectEvent& e) {
        onLeave(e.self());
    });
    mTick = bus.emplaceListener<ll::event::ServerLevelTickEvent>([this](ll::event::ServerLevelTickEvent&) { onTick(); });
    // Saving a player once the server is stopping crashes BDS (Player::save inside ServerStoppingEvent), and the mod is
    // disabled before the players are disconnected. So everyone is saved and released when the "stop" command arrives,
    // while everything still runs. A stop without the command (crash, killed process) keeps the last regular save: the
    // next server waits until this one's heartbeat is old, then starts from that save (may go back, never duplicates).
    mStopCommand = bus.emplaceListener<ll::event::ExecutingCommandEvent>([this](ll::event::ExecutingCommandEvent& e) {
        if (isStopCommand(e.commandContext().mCommand)) releaseAll();
    });
    mStopping = bus.emplaceListener<ll::event::ServerStoppingEvent>([this](ll::event::ServerStoppingEvent&) {
        if (!mOwned.empty()) getSelf().getLogger().warn("{}", say(Msg::NotSavedAtStop, mOwned.size()));
    });
    mStore->heartbeat(nowMs());
    return true;
}

bool InventorySyncMod::disable() {
    // no saving here: when the server stops, this runs after the stopping event, where saving a player crashes
    mJoin.reset();
    mLeave.reset();
    mTick.reset();
    mStopCommand.reset();
    mStopping.reset();
    return true;
}

std::unique_ptr<CompoundTag> InventorySyncMod::onLoad(Player const& client, std::unique_ptr<CompoundTag> tag) {
    if (!mStore) return tag;
    std::string uuid = client.getUuid().asString();
    std::string name = client.getRealName();
    auto&       log  = getSelf().getLogger();

    // Clear markers left over from an earlier connection attempt that ended before joining.
    mBlocked.erase(uuid);
    mPending.erase(uuid);
    if (mNew.erase(uuid)) mStore->unclaim(uuid, 0);
    mUnreleased.erase(uuid);

    bool          claimed        = false;
    std::uint64_t claimedVersion = 0;
    try {
        auto record = mStore->read(uuid);
        auto now    = nowMs();
        if (record && !record->owner.empty() && record->owner != mConfig.server
            && mStore->alive(record->owner, now, mConfig.aliveTimeoutSecs * 1000LL)) {
            mBlocked[uuid] = BlockReason::Busy;
            log.warn("{}", say(Msg::StillOwned, name, record->owner));
            return tag;
        }
        if (record) {
            if (!mStore->claim(uuid, record->version)) {
                mBlocked[uuid] = BlockReason::Busy;
                log.warn("{}", say(Msg::AlreadyClaimed, name, record->version));
                return tag;
            }
            claimed        = true;
            claimedVersion = record->version;
            if (!record->owner.empty() && record->owner != mConfig.server) {
                log.warn("{}", say(Msg::OwnerStopped, name, record->owner, record->version));
            }
            auto shared = CompoundTag::fromBinaryNbt(record->data);
            if (!shared) throw std::runtime_error("broken shared data");
            if (tag) {
                // the first time this server's own items are replaced by the shared ones: keep them
                if (mStore->keepFirstBackup(uuid, extractShared(*tag).toBinaryNbt())) {
                    log.info("{}", say(Msg::BackedUp, name, mConfig.server));
                }
                mergeShared(*tag, *shared);
            } else {
                mPending[uuid] = record->data; // first time on this server: applied once the player exists
            }
            auto loadedVersion = record->version;
            auto loadedBy      = record->savedBy;
            record->version    = loadedVersion + 1;
            record->owner      = mConfig.server;
            record->ownerSince = now;
            record->name       = name;
            mStore->write(uuid, *record);
            mOwned[uuid] = record->version;
            log.info("{}", say(Msg::Loaded, name, loadedVersion, loadedBy));
        } else {
            if (!mStore->claim(uuid, 0)) {
                mBlocked[uuid] = BlockReason::Busy;
                log.warn("{}", say(Msg::AlreadyClaimed, name, 0));
                return tag;
            }
            claimed        = true;
            claimedVersion = 0;
            if (tag) {
                auto nbt = extractShared(*tag).toBinaryNbt();
                mStore->keepFirstBackup(uuid, nbt);
                Record fresh{1, mConfig.server, now, now, mConfig.server, name, std::move(nbt)};
                mStore->write(uuid, fresh);
                mOwned[uuid] = 1;
                log.info("{}", say(Msg::StartedHere, name));
            } else {
                mNew.insert(uuid); // brand new everywhere: recorded once the player exists
            }
        }
    } catch (std::exception const& e) {
        if (claimed) mStore->unclaim(uuid, claimedVersion);
        mPending.erase(uuid);
        mNew.erase(uuid);
        mBlocked[uuid] = BlockReason::Error;
        log.error("{}", say(Msg::ReadFailed, name, e.what()));
    }
    return tag;
}

void InventorySyncMod::onJoin(Player& player) {
    std::string uuid = player.getUuid().asString();
    if (auto it = mBlocked.find(uuid); it != mBlocked.end()) {
        BlockReason reason = it->second;
        mBlocked.erase(it);
        if (reason == BlockReason::Error) {
            player.disconnect(std::string(text(mLang, Msg::KickError)));
        } else {
            player.disconnect(mConfig.kickMessage.empty() ? std::string(text(mLang, Msg::Kick)) : mConfig.kickMessage);
        }
        return;
    }
    if (auto it = mPending.find(uuid); it != mPending.end()) {
        auto shared = CompoundTag::fromBinaryNbt(it->second);
        mPending.erase(it);
        if (shared) {
            // Apply only what is shared. Calling Player::load on an already-joined player also resets game mode,
            // abilities and other per-server state BDS had just set up.
            applyItems(player, *shared);
            applyExperience(player, *shared);
        }
    }
    if (mNew.erase(uuid)) {
        try {
            if (auto existing = mStore->read(uuid)) {
                getSelf().getLogger().warn(
                    "{}",
                    say(Msg::OwnershipLost,
                        player.getRealName(),
                        existing->owner.empty() ? existing->savedBy : existing->owner,
                        existing->version)
                );
                player.disconnect(mConfig.kickMessage.empty() ? std::string(text(mLang, Msg::Kick)) : mConfig.kickMessage);
                return;
            }
            CompoundTag full;
            player.save(full);
            auto now = nowMs();
            mStore->write(
                uuid,
                Record{1, mConfig.server, now, now, mConfig.server, player.getRealName(), extractShared(full).toBinaryNbt()}
            );
            mOwned[uuid] = 1;
            getSelf().getLogger().info("{}", say(Msg::StartedHere, player.getRealName()));
        } catch (std::exception const& e) {
            mStore->unclaim(uuid, 0);
            getSelf().getLogger().error("{}", say(Msg::SaveFailed, player.getRealName(), e.what()));
            player.disconnect(std::string(text(mLang, Msg::KickError)));
        }
    }
}

bool InventorySyncMod::saveOwned(Player& player, bool release) {
    std::string uuid = player.getUuid().asString();
    auto        it   = mOwned.find(uuid);
    if (it == mOwned.end()) return false;
    // Still joining with the shared items not put in yet: saving now would replace the shared items with empty ones.
    if (mPending.contains(uuid)) return false;
    try {
        auto record = mStore->read(uuid);
        if (record && (record->owner != mConfig.server || record->version != it->second)) {
            std::string holder = record->owner.empty() ? record->savedBy : record->owner;
            getSelf().getLogger().warn("{}", say(Msg::OwnershipLost, player.getRealName(), holder, record->version));
            mOwned.erase(it);
            mUnreleased.erase(uuid);
            if (!release) {
                player.disconnect(mConfig.kickMessage.empty() ? std::string(text(mLang, Msg::Kick)) : mConfig.kickMessage);
            }
            return false;
        }
        CompoundTag full;
        player.save(full);
        auto   now = nowMs();
        Record next{
            record ? record->version + 1 : it->second + 1,
            release ? "" : mConfig.server,
            release ? 0 : (record ? record->ownerSince : now),
            now,
            mConfig.server,
            player.getRealName(),
            extractShared(full).toBinaryNbt()
        };
        mStore->write(uuid, next);
        if (release) mOwned.erase(it);
        else it->second = next.version;
        return true;
    } catch (std::exception const& e) {
        getSelf().getLogger().error("{}", say(Msg::SaveFailed, player.getRealName(), e.what()));
        return false;
    }
}

bool InventorySyncMod::releaseUnchanged(std::string const& uuid) {
    // Left before the shared items were put into the player: keep the record's items and only release ownership.
    auto it = mOwned.find(uuid);
    if (it == mOwned.end()) {
        mUnreleased.erase(uuid);
        return true;
    }
    try {
        auto record = mStore->read(uuid);
        if (record && record->owner == mConfig.server && record->version == it->second) {
            record->version    = record->version + 1;
            record->owner      = "";
            record->ownerSince = 0;
            mStore->write(uuid, *record);
        }
    } catch (std::exception const& e) {
        getSelf().getLogger().error("{}", say(Msg::ReleaseFailed, uuid, e.what()));
        return false;
    }
    mOwned.erase(it);
    mUnreleased.erase(uuid);
    return true;
}

void InventorySyncMod::onLeave(Player& player) {
    std::string uuid    = player.getUuid().asString();
    bool        pending = mPending.erase(uuid) > 0;
    if (mNew.erase(uuid)) {
        mStore->unclaim(uuid, 0);
        return;
    }
    if (pending && mOwned.contains(uuid)) {
        if (!releaseUnchanged(uuid)) mUnreleased.insert(uuid);
        return;
    }
    saveOwned(player, true);
}

void InventorySyncMod::onTick() {
    ++mTicks;
    if (mTicks % 100 == 0) {
        for (auto const& uuid : std::set<std::string>(mUnreleased)) {
            if (!mOwned.contains(uuid)) mUnreleased.erase(uuid);
            else releaseUnchanged(uuid);
        }
        try {
            mStore->heartbeat(nowMs());
        } catch (...) {
        }
    }
    if (mTicks % (static_cast<std::uint64_t>(mConfig.saveSeconds) * 20) == 0) {
        if (auto level = ll::service::getLevel()) {
            level->forEachPlayer([&](Player& p) {
                saveOwned(p, false);
                return true;
            });
        }
    }
}

bool InventorySyncMod::isStopCommand(std::string_view command) {
    while (!command.empty() && (command.front() == ' ' || command.front() == '/')) command.remove_prefix(1);
    while (!command.empty() && command.back() == ' ') command.remove_suffix(1);
    return command.size() == 4 && std::tolower(static_cast<unsigned char>(command[0])) == 's'
        && std::tolower(static_cast<unsigned char>(command[1])) == 't'
        && std::tolower(static_cast<unsigned char>(command[2])) == 'o'
        && std::tolower(static_cast<unsigned char>(command[3])) == 'p';
}

void InventorySyncMod::releaseAll() {
    for (auto const& uuid : std::set<std::string>(mUnreleased)) releaseUnchanged(uuid);
    for (auto const& uuid : mNew) mStore->unclaim(uuid, 0);
    mNew.clear();
    auto pending = std::move(mPending);
    mPending.clear();
    for (auto const& [uuid, _] : pending) {
        if (mOwned.contains(uuid) && !releaseUnchanged(uuid)) mUnreleased.insert(uuid);
    }
    if (auto level = ll::service::getLevel()) {
        level->forEachPlayer([&](Player& p) {
            saveOwned(p, true);
            return true;
        });
    }
}

} // namespace inventory_sync

LL_REGISTER_MOD(inventory_sync::InventorySyncMod, inventory_sync::InventorySyncMod::getInstance());
