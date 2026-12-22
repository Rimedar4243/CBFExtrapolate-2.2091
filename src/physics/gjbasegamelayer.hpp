#pragma once

#include <Geode/Geode.hpp>

#include "gravity.hpp"

namespace phys {
cocos2d::CCArray *getGroup(GJBaseGameLayer *pl, int groupID);
void redirectPlayerForce(PlayerObject *player, float rotation, float modifier,
                         float minimum, float maximum);

// What the teleports of one predicted step did. The camera part (what GD
// tells the camera at a teleport portal) is only noted here: the drawn camera
// follows it when it is stepped along the prediction.
enum CameraCue : int {
  kCameraCheckLimit = 1, // jump to the player if it left the view
  kCameraEase = 2,
  kCameraInstant = 4,
};
struct Teleported {
  double y = 0.0;
  int cameraCue = 0;
};
inline Teleported teleported;

// this function is a nightmare
void teleportPlayer(GJBaseGameLayer *pl, TeleportPortalObject *object,
                    PlayerObject *player);
} // namespace phys