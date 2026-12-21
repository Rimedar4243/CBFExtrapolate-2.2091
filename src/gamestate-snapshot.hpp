#pragma once

#include <Geode/Geode.hpp>
#include <cstddef>
#include <cstring>
#include <memory>
#include <type_traits>

// Saves and restores a GJGameState around the extrapolated draw.
//
// GD 2.2091 bindings (Geode 6) keep GJGameState copy-assignable and every
// container is a real std:: container, so the normal copy is used whenever the
// compiler allows it. Older bindings put a CCPoint in a union, which removed the
// copy operations: for those the plain fields are copied as raw bytes and the
// containers are rebuilt one by one.
//
// One snapshot lives as long as the layer and is captured again every frame:
// copying into the same object lets the containers keep their memory, so a
// frame does not allocate a whole new copy of the game state.
class GameStateSnapshot {
  static constexpr bool kCopyable =
      std::is_copy_constructible_v<GJGameState> &&
      std::is_copy_assignable_v<GJGameState>;

public:
  GameStateSnapshot() = default;

  ~GameStateSnapshot() {
    if (!m_live) {
      return;
    }
    if constexpr (kCopyable) {
      std::destroy_at(saved());
    } else {
      destroyContainers(*saved());
    }
  }

  GameStateSnapshot(const GameStateSnapshot &) = delete;
  GameStateSnapshot &operator=(const GameStateSnapshot &) = delete;

  void capture(const GJGameState &src) {
    if (!m_live) {
      if constexpr (kCopyable) {
        std::construct_at(saved(), src);
      } else {
        copyRaw(*saved(), src);
      }
      m_live = true;
      return;
    }
    if constexpr (kCopyable) {
      *saved() = src;
    } else {
      destroyContainers(*saved());
      copyRaw(*saved(), src);
    }
  }

  // only after capture()
  void restore(GJGameState &dst) const {
    if constexpr (kCopyable) {
      dst = *saved();
    } else {
      destroyContainers(dst);
      copyRaw(dst, *saved());
    }
  }

private:
  // Fallback path only. Every container member of GJGameState must be listed
  // here (names as of the 2.2091 bindings).
  template <class F> static void forEachContainer(F &&f) {
    f(&GJGameState::m_spawnChannelRelated0);
    f(&GJGameState::m_spawnChannelRelated1);
    f(&GJGameState::m_tweenActions);
    f(&GJGameState::m_gameObjectPhysics);
    f(&GJGameState::m_positionHistory);   // was m_unkVecFloat1
    f(&GJGameState::m_activatedObjectIDs);
    f(&GJGameState::m_stateObjects);
    f(&GJGameState::m_gameEventTriggers); // was m_unkMapPairGJGameEventIntVectorEventTriggerInstance
    f(&GJGameState::m_gameEventCounts);   // was m_unkMapPairGJGameEventIntInt
    f(&GJGameState::m_enterEffectInstanceVectors);
    f(&GJGameState::m_exitEffectInstanceVectors);
    f(&GJGameState::m_enterChannelMap);
    f(&GJGameState::m_exitChannelMap);
    f(&GJGameState::m_moveEffectInstances);
    f(&GJGameState::m_rotateEffectInstances);
    f(&GJGameState::m_scaleEffectInstances);
    f(&GJGameState::m_fadeEffectInstances);
    f(&GJGameState::m_tintEffectInstances);
    f(&GJGameState::m_unsortedAreaEffects);
    f(&GJGameState::m_advanceFollowInstances);
    f(&GJGameState::m_dynamicMoveActions);
    f(&GJGameState::m_dynamicRotateActions);
    f(&GJGameState::m_sfxTriggerChannels); // was m_unkUMap8
    f(&GJGameState::m_proximityVolumeRelated);
    f(&GJGameState::m_songChannelStates);
    f(&GJGameState::m_songTriggerStateVectors);
    f(&GJGameState::m_sfxTriggerStates);
  }

  // `to` must not hold live containers
  static void copyRaw(GJGameState &to, const GJGameState &from) {
    std::memcpy(static_cast<void *>(&to), &from, sizeof(GJGameState));
    forEachContainer([&](auto member) {
      std::construct_at(&(to.*member), from.*member);
    });
  }

  static void destroyContainers(GJGameState &s) {
    forEachContainer([&](auto member) { std::destroy_at(&(s.*member)); });
  }

  GJGameState *saved() const {
    return std::launder(
        reinterpret_cast<GJGameState *>(const_cast<std::byte *>(m_storage)));
  }

  alignas(GJGameState) std::byte m_storage[sizeof(GJGameState)];
  bool m_live = false;
};
