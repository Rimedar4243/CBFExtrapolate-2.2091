
#include "gjbasegamelayer.hpp"

#include <Geode/Geode.hpp>
#include <cmath>
#include <utility>

namespace phys {
// Read-only group lookup. Everything in phys:: runs for the fake (visual)
// players only, so it must never create a group in the real level the way
// GD's own getGroup does lazily: a missing group simply has no members.
cocos2d::CCArray *getGroup(GJBaseGameLayer *pl, int groupID) {
  if (groupID < 0)
    groupID = 0;
  if (groupID > 9999)
    groupID = 9999;
  if (static_cast<size_t>(groupID) >= pl->m_groups.size())
    return nullptr;

  return pl->m_groups.at(groupID);
}

// GD's PlayerObject::redirectPlayerForce: turns the velocity into the given
// direction, then applies the modifier and the speed limits.
void redirectPlayerForce(PlayerObject *player, float rotation, float modifier,
                         float minimum, float maximum) {
  float angle = rotation * 0.017453292f;
  float x = static_cast<float>(player->m_platformerXVelocity);
  float y = static_cast<float>(player->m_yVelocity);

  float turn = angle - std::atan2(y, x);
  float c = std::cos(turn);
  float s = std::sin(turn);
  cocos2d::CCPoint velocity = {(x * c - y * s) * modifier,
                               (y * c + x * s) * modifier};

  float length =
      std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y);
  if (maximum > 0.f && length > maximum) {
    velocity = velocity * (maximum / length);
  } else if (minimum > 0.f && length < minimum) {
    if (length == 0.f) {
      velocity = cocos2d::CCPoint(std::cos(angle) * minimum,
                                  std::sin(angle) * minimum);
    } else {
      velocity = velocity * (minimum / length);
    }
  }

  if (player->m_isSideways) {
    std::swap(velocity.x, velocity.y);
  }

  player->m_yVelocity = velocity.y;
  player->m_isAccelerating = true;
  if (player->m_isPlatformer) {
    player->m_platformerXVelocity = velocity.x;
    player->m_affectedByForces = true;
  }
}

// Teleport portals with "redirect dash": GD turns a running dash into the
// direction the portal faces.
static void redirectDash(PlayerObject *player, float rotation) {
  float x = static_cast<float>(player->m_dashX);
  float y = static_cast<float>(player->m_dashY);

  float turn = rotation * 0.017453292f - std::atan2(y, x);
  float c = std::cos(turn);
  float s = std::sin(turn);
  float newX = x * c - y * s;
  float newY = x * s + y * c;

  int angle = static_cast<int>(-(std::atan2(newY, newX) * 57.29578f));
  if (player->m_isSideways) {
    angle -= 90;
    std::swap(newX, newY);
  }
  angle %= 360;
  if (angle < 0) {
    angle += 360;
  }

  player->m_dashAngle = -angle;
  player->m_dashX = newX;
  player->m_dashY = newY;
  if (newX < 0.f) {
    player->doReversePlayer(!player->m_isSideways);
  } else if (newX > 0.f) {
    player->doReversePlayer(player->m_isSideways);
  }
}

// this function is a nightmare
void teleportPlayer(GJBaseGameLayer *pl, TeleportPortalObject *object,
                    PlayerObject *player) {
  // Only ever called for a fake player. GD's own null-player path writes into
  // the layer's memory, which a visual-only prediction must never do.
  if (!player || !object) {
    return;
  }
  player->m_wasTeleported = true;
  float yBefore = player->getPositionY();

  // Computed locally: the portal is a real level object and must not be
  // written to by the visual simulation.
  float teleportYOffset = object->m_teleportYOffset;
  if (object->m_orangePortal) {
    CCPoint bluePortalStartPos = object->getStartPos();
    CCPoint orangePortalStartPos = object->m_orangePortal->getStartPos();
    teleportYOffset = orangePortalStartPos.y - bluePortalStartPos.y;
  }

  cocos2d::CCPoint playerPos = player->getPosition();
  TeleportPortalObject *destination = object->m_orangePortal;
  if (!destination) {
    int targetGroupID = object->m_targetGroupID;
    if (targetGroupID > 0) {
      cocos2d::CCArray *group = getGroup(pl, targetGroupID);
      // GD picks a random member of a multi-portal group. A prediction cannot
      // know which one, and calling rand() here would consume the game's own
      // random sequence (and so change what real random triggers roll):
      // only a single, unambiguous destination is predicted.
      if (group && group->count() == 1) {
        destination = (TeleportPortalObject *)group->objectAtIndex(0);
      }
    }
  }

  if (destination) {
    CCPoint destinationPos;
    CCPoint portalPos = object->getPosition();
    player->m_lastPortalPos = object->getPosition();
    player->m_lastActivatedPortal = object;
    player->m_fallStartY = 0.0;
    if (object->m_objectID == 0x2eb) {
      float dy = teleportYOffset;
      portalPos = object->getRealPosition();

      destinationPos =
          cocos2d::CCPoint{player->getPosition().x, portalPos.y + dy};
    } else {
      destinationPos = destination->getPosition();
    }
    if (object->m_saveOffset) {
      portalPos = object->getRealPosition();

      portalPos -= playerPos;
      destinationPos -= portalPos;
    }
    if (object->m_ignoreX) {
      destinationPos.x = playerPos.x;
    }
    if (object->m_ignoreY) {
      destinationPos.y = playerPos.y;
    }
    player->setPosition(destinationPos);
  }

  if (object->m_gravityMode > 0) {
    bool gravity = false;

    if (object->m_gravityMode == 2) {
      gravity = true;
    } else if (object->m_gravityMode == 3) {
      gravity = !player->m_isUpsideDown;
    }

    phys::flipGravity(player, gravity);
  }

  float forceRelated;
  if (destination) {
    float gravityForceMod = 90.0;
    int objectID = destination->m_objectID;
    if (objectID == 0x26 || objectID == 0x2eb || objectID == 0x2ed ||
        objectID == 0x810 || objectID == 0xb56) {
      gravityForceMod = 180.0;
    }

    float flipMod = destination->isFlipX() ? 180.0f : 0.0f;
    forceRelated = flipMod + (gravityForceMod - destination->getRotationX());

  } else {
    float flipMod = object->isFlipX() ? 180.0f : 0.0f;
    forceRelated = flipMod - object->getRotationX();
  }

  if (object->m_redirectForceEnabled) {
    phys::redirectPlayerForce(player, forceRelated, object->m_redirectForceMod,
                              object->m_redirectForceMin,
                              object->m_redirectForceMax);
  } else {
    if (object->m_staticForceEnabled) {
      float force = object->m_staticForce;
      if (force == 0.0 && !object->m_staticForceAdditive) {
        player->m_isAccelerating = false;
        player->m_yVelocity = 0.0;
        if (player->m_isPlatformer) {
          player->m_platformerXVelocity = 0.0;
          player->m_affectedByForces = false;
        }
      } else {
        float forceMod = forceRelated * 0.01745329;
#ifdef GEODE_IS_WINDOWS
        cocos2d::CCPoint p = cocos2d::ccpForAngle(forceMod);
#else
        cocos2d::CCPoint p = CCPoint{
            (float)std::cos(((float)forceMod)),
            (float)std::sin(((float)forceMod)),
        }; // ccpForAngle isn't defined on macOS fsr
#endif

        float length = p.getLength();
        if (length > 0.0) {
          cocos2d::CCPoint forceVector = p * (force / length);
          if (player->m_isSideways) {
            float x = forceVector.x;
            forceVector.x = forceVector.y;
            forceVector.y = x;
          }

          player->m_isAccelerating = true;
          double newYVelocity = forceVector.y;
          if (object->m_staticForceAdditive) {
            newYVelocity += player->m_yVelocity;
          }
          player->m_yVelocity = newYVelocity;
          if (player->m_isPlatformer) {
            double newXVelocity = forceVector.x;
            if (object->m_staticForceAdditive) {
              newXVelocity += player->m_platformerXVelocity;
            }
            player->m_platformerXVelocity = newXVelocity;
            player->m_affectedByForces = true;
          }
        }
      }
    }
  }

  if (object->m_snapGround) {
    player->m_lastGroundedPos = player->getPosition();
  }

  if (player->m_isDashing && object->m_redirectDash) {
    redirectDash(player, forceRelated);
  }

  if (destination) {
    teleported.y += player->getPositionY() - yBefore;
    teleported.cameraCue |= kCameraCheckLimit;
    if (object->m_teleportEase) {
      teleported.cameraCue |= kCameraEase;
    }
    if (object->m_instantCamera) {
      teleported.cameraCue |= kCameraInstant;
    }
  }
}
} // namespace phys