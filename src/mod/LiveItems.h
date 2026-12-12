#pragma once
// Items of a player who is already in the world. Loading a tag replaces the inventory but not what is worn,
// held in the offhand or kept in the ender chest, so those go through their containers here.

#include "mc/deps/nbt/CompoundTag.h"

class Player;

namespace inventory_sync {

/** Puts the shared tag's items in place (the same four places), replacing what was there. */
void applyItems(Player& player, CompoundTag const& shared);

/** Sets the experience (level and progress) from the shared tag, when it has them. */
void applyExperience(Player& player, CompoundTag const& shared);

} // namespace inventory_sync
