<p align="left">
  <a href="README.ja.md">日本語</a> &nbsp;·&nbsp; <a href="README.zh-CN.md">简体中文</a>
</p>

# InventorySync for LeviLamina

**Version 0.2.3** · **Author: Noyn** · **Windows x64** · **Minecraft 1.26.60**

A [LeviLamina](https://github.com/LiteLDev/LeviLamina) mod that shares player data between several Bedrock Dedicated Servers, so a player keeps the same inventory on every linked server.

No proxy plugin is needed. The servers only share a folder.

## Table of Contents

1. [Features](#features)
2. [What is shared](#what-is-shared)
3. [How it works](#how-it-works)
4. [Safety: no duplication, and failing closed](#safety-no-duplication-and-failing-closed)
5. [Requirements](#requirements)
6. [Installation](#installation)
7. [Configuration](#configuration)
8. [Stopping and restarting](#stopping-and-restarting)
9. [Troubleshooting](#troubleshooting)
10. [Upgrading from 0.1.0](#upgrading-from-010)
11. [Building](#building)
12. [Tested](#tested)
13. [Version history](#version-history)
14. [Acknowledgments](#acknowledgments)
15. [License](#license)

## Features

- Shares the inventory, armour, offhand, selected hotbar slot, ender chest and experience across every linked server, in both directions.
- Copies items exactly as they are: enchantments, custom names, durability, lore, shulker box contents and everything else stored in the item.
- Keeps the rest of the player per server: position, dimension, spawn point, game mode, permissions, health, hunger, potion effects and recipes are not shared.
- Saves regularly while a player is online, so a crash loses at most the time since the last regular save.
- Prevents ownership races: a record owned by a server that is still sending heartbeats is not taken by another server, and each version is claimed atomically (`mkdir`) so two servers cannot take the same version at once.
- Keeps a first-time backup and a history of older shared data, for recovery by hand.

## What is shared

| Shared | Not shared (stays per server) |
| --- | --- |
| Inventory, slots 0–35 | Position and dimension |
| Helmet, chestplate, leggings, boots | Spawn point |
| Offhand | Game mode |
| Selected hotbar slot | Permissions |
| Ender chest, slots 0–26 | Health and hunger |
| Experience — level and progress, which together are the total XP | Potion effects, movement speed and other attributes |
| | Recipes |

In short: what the player is carrying is shared. Where they are, and how they are doing, is not.

Under the hood, the shared part is taken straight from the player's saved data, with no conversion. The NBT keys copied are `Inventory`, `Armor`, `Offhand`, `SelectedInventorySlot`, `EnderChestInventory`, `PlayerLevel` and `PlayerLevelProgress`. For attributes, only `minecraft:player.level` and `minecraft:player.experience` are replaced; every other attribute in the player's own data is kept as it is. That is also why a record saved by InventorySync 0.1.0 still loads: any health, hunger or effect data in it is simply ignored now.

Items are stored as the original Minecraft NBT, so nothing about an item is lost in translation — as long as the item itself exists on every linked server (see [Requirements](#requirements)).

## How it works

Every linked server points at the same **shared folder**. For each player, that folder holds the newest shared data and records which server **owns** it right now. A record also carries a version number that goes up by one on every save, who saved it last, and when.

```
s1 ─┐
    ├─ shared folder ── players/<uuid>.json  (newest data + owner)
s2 ─┘                         ├─ players/<uuid>.history/  (older versions)
                              ├─ claims/<uuid>/<version>  (atomic version claim)
                              ├─ alive/<server>           (heartbeats)
                              └─ backup/<server>/<uuid>.nbt
```

### Joining

1. BDS reads the player's data from its own world.
2. InventorySync hooks that moment (`LevelStorage::loadServerPlayerData`) and puts the shared data in before the player is created, so the client receives the right inventory from the start.
3. That server becomes the owner of the record.

There is one exception. If this is the player's first time on this particular server, BDS has no data for them in this world yet. The shared data is then applied just after they join instead: inventory, armour, offhand, ender chest, the selected hotbar slot and experience are applied directly (without reloading the whole player save, so game mode and permissions stay intact), and the inventory is sent to the client again. If the player disconnects before that completes, the record is released unchanged rather than overwritten.

A player who has no shared record anywhere yet starts from this server's own items. A version 1 record is created from them, and that becomes the shared data from then on.

### While playing

- The data of every online player is saved every `saveSeconds` (default 60 seconds). This is the crash safety net: if the server stops unexpectedly, the next server starts from the last regular save.
- Each server also writes a heartbeat regularly (every 100 ticks) to `alive/<server>`, so other servers can tell whether it is still running.

### Leaving

On quit, kick, or `/transfer` to another server, the data is saved and released at once (the owner is cleared). The next server can take it straight away, with no waiting.

### Stopping the server

When the plain `stop` command runs, everyone online is saved and released while the server is still running. This matters: saving a player once the server has already started stopping crashes BDS, and the mod is disabled before players are disconnected, so the `stop` command is the moment the save has to happen.

If the server stops any other way — a crash, or the process being killed — the last regular save is used instead. The next server waits until the stopped server's heartbeat is old enough (see `aliveTimeoutSeconds`), then starts from that save. The player may go back a little, but items are never duplicated.

## Safety: no duplication, and failing closed

InventorySync is built around one rule: a record owned by a server that is still alive is never taken by another server.

- **Still owned:** if a player tries to join a second server while the first one still owns their data and is running, they are disconnected with a message asking them to wait a few seconds and join again. The default message is: “Your items are still being saved on the server you left. Please wait a few seconds and join again.” You can replace it with `kickMessage` in the config.
- **Owner stopped without releasing:** if the owning server stopped without releasing the record, the last save is used, and the log notes which version it started from. If that server was only frozen for longer than `aliveTimeoutSeconds` and later resumes, it detects that ownership moved on, refuses to overwrite the newer record, and disconnects the stale session (set `aliveTimeoutSeconds` higher than any temporary stall so a slow server is not treated as stopped).
- **Broken shared data:** if the shared data cannot be read or is broken, the player is not let in at all (with an error message rather than the wait prompt), rather than being given a guessed or empty inventory. The failure is written to the log, so the cause can be found instead of the items being lost.
- **Atomic writes:** every file is written to a temporary file first and then renamed over the old one, so a reader never sees a half-written file.

### Backups and history

These are safety nets, not something a player ever sees.

- **First-time backup:** when a server first replaces a player's own items with the shared ones, it keeps that server's own copy once, in `backup/<server>/<uuid>.nbt`. It is never overwritten afterwards. This also happens for a player who has no shared record yet — their items at that moment are kept before sharing starts.
- **History:** before a record is overwritten, the previous version is copied to `players/<uuid>.history/<version>.json`. The newest versions are kept and the oldest are removed once there are more than `keepHistory` (default 20). Set `keepHistory` to `0` to keep no history. These files are there for recovery by hand; InventorySync does not restore from them on its own.

## Requirements

- Bedrock Dedicated Server with LeviLamina **26.60.0** (BDS 1.26.60.x). Build against the version your servers run. The current release of InventorySync is **0.2.3**.
- All linked servers must be able to reach the shared folder — the same machine, or a network folder that supports rename (atomic rename is what makes the writes safe).
- The linked servers should run the same add-ons, so that every item exists on every server. An item that does not exist on the server a player joins cannot be given to them there.
- The linked servers must use different `server` names in their configs (see below). Two servers with the same name would both claim to be the same owner.

## Installation

With [lip](https://lip.levimc.org), in each linked server folder:

```bash
lip install github.com/liNoyn/InventorySync
```

Or install manually on every linked server. Only the `server` name differs between them; everything else, especially `store`, must be the same.

1. Copy `InventorySync` (the built mod folder) to `mods/` on every linked server.
2. Start the server once. `mods/InventorySync/config.json` is created, with `server` left empty. While `server` is empty, InventorySync loads but does nothing — nothing is shared yet.
3. Edit `mods/InventorySync/config.json`: set `server` to a unique name for this server (for example `s1`, `s2`), and `store` to the shared folder (the same path on every server). Restart the server.
4. Check the log. When sharing starts, it says which server it is sharing as and which folder it is using, for example: `Sharing as server s1: <path to the shared folder>`.

```json
{
  "server": "s1",
  "store": "../../../.inventory-sync",
  "language": "en",
  "kickMessage": "",
  "saveSeconds": 60,
  "aliveTimeoutSeconds": 30,
  "keepHistory": 20
}
```

The example `store` above is a relative path. A relative path is relative to the mod folder (`mods/InventorySync/`), so `../../../.inventory-sync` sits next to the server's folders, outside any one server's world. An absolute path works too. Whichever you choose, every linked server must resolve it to the same folder.

> **Before enabling InventorySync on a live network, back up the worlds of every linked server.** The first-time backup covers a player's items, but it is not a substitute for a world backup.

## Configuration

`mods/InventorySync/config.json` is created on the first start. If it cannot be read, or the shared folder cannot be used, InventorySync logs an error and shares nothing, rather than guessing.

| Key | Default | Meaning |
| --- | --- | --- |
| `server` | `""` (empty) | This server's name, unique among the linked servers. Empty: InventorySync does nothing. Set this first — it is the one value that must differ per server. |
| `store` | `"../../../.inventory-sync"` | The shared folder. A relative path is relative to the mod folder. Every linked server must point at the same folder. |
| `language` | `"en"` | `en`, `ja` or `zh`, for the log and the message shown to players. `zh-CN` and `zh_CN` are also accepted as `zh`. Anything else falls back to `en`. |
| `kickMessage` | `""` (empty) | Message shown when a player must wait because their data is still owned by another server. Empty: the built-in text in the configured language. Set your own text here if you want to tell players which server to go back to, or how long to wait. |
| `saveSeconds` | `60` | How often online players are saved, in seconds (minimum 10 — a smaller value is raised to 10). Shorter means less can be lost in a crash, but more writes to the shared folder. |
| `aliveTimeoutSeconds` | `30` | A server without a heartbeat for this long counts as stopped (minimum 10). After this, another server may take over its records from the last save. Shorter means a crashed server's players can move sooner; longer means less chance of taking over a server that is only briefly slow to write its heartbeat. |
| `keepHistory` | `20` | How many old versions of the shared data are kept per player in `players/<uuid>.history/`. `0` keeps none. |

### The built-in wait message

When `kickMessage` is empty, the player sees this text, in the server's configured language:

- English: “Your items are still being saved on the server you left. Please wait a few seconds and join again.”
- 日本語: 「前のサーバーで持ち物の保存が終わっていません。数秒待ってから、もう一度入ってください。」
- 简体中文: 「你的物品仍在上一个服务器保存中。请等待几秒后重新进入。」

## Stopping and restarting

- **Always stop with the `stop` command.** That is the only way InventorySync can save and release every online player cleanly. Do not just close the window or kill the process while players are online if you can avoid it.
- **Restarting one server** is fine: its players' data is released when they leave or when it stops, and the other servers keep working from the shared folder.
- **Restarting every server at once** is also fine, as long as each one is stopped with `stop`. The shared folder keeps the newest data, and the first server a player joins afterwards takes ownership from there.
- **After a crash**, a player may be asked to wait until the crashed server's heartbeat is old enough, and then starts from the last regular save. That is expected — it is the trade-off that keeps items from being duplicated.

## Troubleshooting

**A player is told to wait and join again.**
Their data is still owned by the server they just left, and that server is still running. This is normal right after leaving or transferring, and usually clears in a few seconds. If it does not clear, check that the server they left is still running and can still reach the shared folder — if it cannot save and release, it keeps owning the record.

**A player starts from slightly older items.**
The server that owned their data stopped without releasing it — a crash, or the process being killed — so the next server started from the last regular save. Check how long ago that save was (`saveSeconds`), and whether the server was stopped with `stop`. Nothing was duplicated; the items are the ones from that save.

**A player cannot join at all.**
Check the log on the server they are trying to join. If the shared data cannot be read, InventorySync keeps the player out on purpose, to protect their items. Look at the record for that player in the shared folder (`players/<uuid>.json`) and the older versions in `players/<uuid>.history/` before changing anything by hand.

**Nothing is shared, and the log says the config was created / `server` is empty.**
The first start creates `config.json` with an empty `server` name, and InventorySync stays inactive until you fill it in and restart. Set `server` to a unique name per server.

**Nothing is shared, and the log says the shared folder cannot be used.**
Check that `store` resolves to the same folder on every server, that the folder exists or can be created, and that the server can write to it and rename files in it. A network folder that does not support rename is not suitable.

**An item is missing on one server but present on another.**
The servers do not run the same add-ons, or the item does not exist on that server. Make the add-ons match across the linked servers.

**A player's own items were replaced the first time they shared.**
That is expected the first time a server takes the shared data. Their previous items on that server are kept once in `backup/<server>/<uuid>.nbt` in the shared folder, and are never overwritten.

## Upgrading from 0.1.0

Records saved by 0.1.0 still load. In 0.1.0, health, hunger and potion effects were part of the shared data; since 0.2.0 they stay per server, so any of those values in an old record are ignored when it is loaded. Nothing needs to be converted by hand.

## Building

Needs [xmake](https://xmake.io) and clang-cl (LLVM) with the MSVC build tools. Build against the LeviLamina version your servers run — the project currently targets LeviLamina **26.60.0**.

```bash
xmake repo -u
xmake f -p windows -a x64 -m release -y --target_type=server
xmake
```

The mod is written to `bin/InventorySync/`. Copy that folder to `mods/` on each server, as in [Installation](#installation).

## Tested

On two local servers (BDS 1.26.60.6 + LeviLamina 26.60.0), with a test client and a real client:

- Inventory, all four armour pieces, offhand, ender chest and experience carried over in both directions; health and effects were not in the shared data
- Leaving one server and joining the other at once: saved on leaving, loaded on joining
- Joining the second server while still online on the first: refused with the message, no duplicate
- The first-time backup was written

## Version history

- **0.2.3** — Added `lip.toml` for [lip](https://lip.levimc.org) installation and LeviMC Resources discovery, plus GitHub Actions release builds.
- **0.2.2** — Renamed from InvLink to InventorySync. Fixed shared items being wiped when a first-time player leaves or the server saves/stops before joining completes; stopped resetting game mode and abilities on first join (`Player::load` replaced by direct item + experience application); added atomic version `claims/` and stale-owner guards so a frozen server cannot overwrite a newer record after recovery; separated the read-error disconnect message from the wait message.
- **0.2.1** — Fixed a crash when the server stops with players online. Players are now saved and released when the `stop` command runs; other stops keep the last regular save.
- **0.2.0** — Shares only inventory, armour, offhand, the selected hotbar slot, ender chest and experience. Health, hunger and potion effects now stay per server. Records saved by 0.1.0 still load, with their health, hunger and effects ignored.

## Acknowledgments

- [LeviLamina](https://github.com/LiteLDev/LeviLamina) by LiteLDev: the mod loader and the game headers InventorySync is built on.

## License

Source code is licensed under **LGPL-3.0-only** ([LICENSE](LICENSE), [COPYING](COPYING)).
