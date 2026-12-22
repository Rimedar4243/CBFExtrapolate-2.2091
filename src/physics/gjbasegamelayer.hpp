#pragma once

#include <Geode/Geode.hpp>

#include "gravity.hpp"

namespace phys {
cocos2d::CCArray *getGroup(GJBaseGameLayer *pl, int groupID);
void redirectPlayerForce(PlayerObject *player, float rotation, float modifier,
                         float minimum, float maximum);

// this function is a nightmare
void teleportPlayer(GJBaseGameLayer *pl, TeleportPortalObject *object,
                    PlayerObject *player);
} // namespace phys