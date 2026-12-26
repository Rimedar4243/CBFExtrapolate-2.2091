#include "bot/bot.hpp"
#include "gamestate-snapshot.hpp"
#include "linux-workaround/early-input.hpp"
#include "physics/collisions.hpp"
#include "physics/gjbasegamelayer.hpp"
#include "physics/player.hpp"
#include "timestamp.hpp"
#include "trajectory/trajectory.hpp"
#include <Geode/Geode.hpp>
#include <Geode/binding/DashRingObject.hpp>
#include <Geode/binding/GameManager.hpp>
#include <Geode/binding/LevelSettingsObject.hpp>
#include <Geode/binding/PauseLayer.hpp>
#ifdef GEODE_IS_WINDOWS
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCScheduler.hpp>
#endif
#include <Geode/modify/EnhancedGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJGroundLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/RingObject.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

static bool g_softToggle = false;
// Set when the mod is switched on or off: what was noted before is out of date.
static bool g_restartPrediction = false;
static bool g_extrapolating = false;
static bool g_predictionCheck = false;
// The "extrapolation-amount" setting: 1 is the automatic lead.
static double g_leadScale = 1.0;

static void setLeadScale(int64_t percent) {
  g_leadScale =
      static_cast<double>(std::clamp<int64_t>(percent, 0, 200)) / 100.0;
}

// Longest lead ever drawn (enough for a steady 20 fps). A longer one only
// comes from a stutter, and drawing that far ahead would throw the icon and
// the camera forward for one frame and back on the next.
static constexpr double kMaxPredictSeconds = 0.125;
// Display interval assumed before the frame pacer has measured one, so the
// long delta of a stutter is never taken for the interval.
static constexpr double kMaxFallbackInterval = 1.0 / 30.0;
// Plausibility bound for the extrapolated camera move, on top of twice what
// the drawn players moved: fast camera tweens stay well inside it, a camera
// that jumps on its own (teleport snap, bad state) does not.
static constexpr double kMaxCameraSpeed = 6000.0; // units per update-second
static constexpr double kCameraSlack = 5.0;       // units
static constexpr double kPhysicsTps = 240.0;
static constexpr int kMaxCameraSteps = 8; // camera updates per drawn frame
// Longest lead in platformer levels, in physics steps: a whole refresh at
// 60 Hz and up.
static constexpr int kMaxPlatformerSteps = 6;

// (see below; the file is only on the machine the mod is tested on)
static bool hasPredictionCheckFile() {
  return file::readString(Mod::get()->getSaveDir() / "prediction-check").isOk();
}

// The key switches the "soft-toggle" setting, so both always agree.
static bool onToggleKey(const Keybind &, bool down, bool repeat, double) {
  if (down && !repeat) {
    bool off = !Mod::get()->getSettingValue<bool>("soft-toggle");
    Mod::get()->setSettingValue<bool>("soft-toggle", off);
    Notification::create(off ? "CBF Extrapolate: Off" : "CBF Extrapolate: On",
                         off ? NotificationIcon::Error
                             : NotificationIcon::Success,
                         0.7f)
        ->show();
  }
  return false; // others may use the same key
}

$on_mod(Loaded) {
  g_softToggle = Mod::get()->getSettingValue<bool>("soft-toggle");
  (void)listenForSettingChanges<bool>("soft-toggle", [](bool value) {
    g_softToggle = value;
    g_restartPrediction = true;
  });
  (void)listenForKeybindSettingPresses("toggle-key", onToggleKey);
  setLeadScale(Mod::get()->getSettingValue<int64_t>("extrapolation-amount"));
  (void)listenForSettingChanges<int64_t>(
      "extrapolation-amount", [](int64_t value) { setLeadScale(value); });
  // The prediction check is a debug tool with no setting in public builds.
  // It is turned on by a file named "prediction-check" in the mod's save
  // folder (kept across updates), or by the setting of a private build's
  // mod.json. Read once when the game starts.
  if (hasPredictionCheckFile()) {
    g_predictionCheck = true;
    log::info("Prediction check is on (prediction-check file in the save "
              "folder)");
  }
  if (Mod::get()->hasSetting("prediction-check")) {
    g_predictionCheck =
        g_predictionCheck ||
        Mod::get()->getSettingValue<bool>("prediction-check");
    (void)listenForSettingChanges<bool>(
        "prediction-check", [](bool value) { g_predictionCheck = value; });
  }

  earlyInputSetup();
}

// ---------------------------------------------------------------------------
// Frame pacing
//
// GD runs physics in whole 240 TPS steps. On a display whose refresh rate does
// not divide 240 (144, 165, 280, 300, 360, 540 Hz...) the number of steps per
// frame alternates (144 Hz: 2,2,1,2,2,1...), so the simulated clock moves in
// an uneven rhythm. GD keeps the leftover time in m_extraDelta, and sampling
// the render at "simulated time + m_extraDelta" would be exact if the frame
// delta were exact. It is not: the delta is a CPU timestamp difference that
// jitters by a fair part of a millisecond even when vsync presents frames at a
// perfectly even interval, and that jitter ends up 1:1 in the drawn position
// and camera. At 480-540 Hz the jitter is a third of the whole frame.
//
// FramePacer keeps a separate presentation clock in double precision. `lock`
// is a floating-point sub-step accumulator: presentation clock minus
// simulated clock. Every frame it gains the presented time (a whole number of
// display intervals) and loses exactly the time GD simulated (whole steps); a
// phase-locked loop pulls it towards m_extraDelta so the clocks never drift
// apart. How the interval and the interval count are found depends on the
// display, which the pacer classifies from 240-frame windows:
//   * GRID (fixed refresh / frame cap, window means agree within 1 %): the
//     interval is a second-order PLL estimate and the interval count comes
//     from the smoothed timeline, so one noisy timestamp can never be taken
//     for a missed refresh, even at 540 Hz. Isolated missed refreshes (2+
//     intervals) are absorbed without losing the lock.
//   * FREE (VRR, changing caps): the interval follows the raw deltas with a
//     slow EMA; a delta only counts as a missed refresh when it is clearly
//     longer (1.75x) than one interval.
//   * Irregular timing (uncapped, no vsync) is told apart from timestamp noise
//     by the frame-to-frame correlation of the deltas: timestamp noise makes
//     consecutive deltas anti-correlated (about -0.5), real variation does
//     not. Then there is nothing to smooth and the drawn clock follows
//     m_extraDelta, exactly like the original formula.
// Switching between the smoothed clock and m_extraDelta blends over a few
// frames, so the drawn clock never jumps. `phase` is that output; the render
// is sampled at simulated time + phase + one display interval.
//
// Only what is drawn uses it. Physics, hitboxes and input processing never
// read any of this.
// ---------------------------------------------------------------------------
struct FramePacer {
  static constexpr double kGridTolerance = 0.35; // of one interval
  static constexpr double kIntervalGain = 0.05;  // FREE: interval EMA
  static constexpr double kPhaseGain = 0.1;      // phase-lock loop gain
  static constexpr double kPeriodGain = 0.01;    // GRID: interval correction
  static constexpr double kFreePeriodGain = 0.04; // FREE: interval correction
  static constexpr double kHitchFactor = 1.75;   // FREE: missed refresh
  static constexpr double kOutputBlend = 0.25;   // output re-converges
  static constexpr double kStableRel = 0.01;     // window means agree -> GRID
  static constexpr double kDriftRel = 0.03;      // window means drift -> FREE
  static constexpr double kNoiseCorr = -0.25;    // regular below this
  static constexpr double kNoiseHysteresis = 0.1;
  static constexpr double kQuietDeviation = 0.02; // of one interval
  static constexpr double kTimeScaleGain = 0.05; // time scale EMA
  static constexpr int kWarmup = 8;              // deltas averaged first
  static constexpr int kWindow = 240;            // frames per window
  static constexpr int kEarlyVerdict = 60;       // first regularity verdict
  static constexpr int kOffGridReset = 6;        // frames before re-seeding
  static constexpr int kMultipleRun = 16;        // same multiple -> new rate
  static constexpr int kTimeScaleWarmup = 8;     // samples before use
  static constexpr double kMaxIntervals = 64.0;
  static constexpr double kMaxFrameSeconds = 0.25;
  // A missed refresh needs this much of a second interval: phone timestamps
  // are noisy enough to reach one half.
  static constexpr double kMissedRefresh = 1.6;
  static constexpr double kCommonRateRel = 0.01; // 60 or 120 Hz within this
#ifdef GEODE_IS_MOBILE
  // Phones and tablets always present on a refresh of the display, so their
  // uneven deltas are timestamp noise, whatever it looks like.
  static constexpr bool kAlwaysOnRefresh = true;
#else
  static constexpr bool kAlwaysOnRefresh = false;
#endif

  bool valid = false;     // phase / dtSmooth usable by the renderer
  double dtSmooth = 0.0;  // display interval, update-delta units
  double phase = 0.0;     // drawn clock - simulated clock (output)
  double lock = 0.0;      // smoothed clock - simulated clock
  double outOffset = 0.0; // decaying output offset after a switch
  double prevExtra = 0.0; // m_extraDelta after the previous update
  int warm = 0;           // deltas averaged into dtSmooth so far
  bool grid = false;      // fixed refresh detected
  // deltas are timestamp noise around an interval
  bool regular = kAlwaysOnRefresh;
  int offGrid = 0;        // consecutive frames off the interval grid
  double offGridSum = 0.0;
  int reseeds = 0;        // GRID re-locks, decays once per window
  int multRun = 0;        // consecutive frames with the same multiple
  double multN = 0.0;

  // window statistics
  double winSum = 0.0;
  double winIntervals = 0.0;
  int winFrames = 0;
  double halfSum = 0.0; // first half of the window
  double halfIntervals = 0.0;
  double lastWindow = 0.0;
  double devMean = 0.0;
  double devPrev = 0.0;
  double corrSum = 0.0;
  double varSum = 0.0;

  double timeScale = 1.0; // update-delta units per real second
  int timeScaleSamples = 0;
  double lastReal = 0.0;
  float lastWarp = -1.f;

  // The clocks jumped (level reset, resume, pause): restart the phase but
  // keep what was learned about the display.
  void invalidate() {
    valid = false;
    offGrid = 0;
    offGridSum = 0.0;
    multRun = 0;
    multN = 0.0;
    lastReal = 0.0;
    resetWindow();
  }

  // The update-delta units changed (time warp): learn everything again.
  void forget() {
    invalidate();
    dtSmooth = 0.0;
    warm = 0;
    grid = false;
    regular = kAlwaysOnRefresh;
    reseeds = 0;
    lastWindow = 0.0;
    devMean = 0.0;
    devPrev = 0.0;
    timeScale = 1.0;
    timeScaleSamples = 0;
  }

  bool timeScaleReady() const {
    return timeScaleSamples >= kTimeScaleWarmup && std::isfinite(timeScale) &&
           timeScale > 0.0;
  }

  // dt: this frame's update delta. extra: m_extraDelta after GD ran its
  // steps. quantum: one physics step. realNow: monotonic clock, seconds.
  void advance(double dt, double extra, double quantum, double realNow) {
    if (!std::isfinite(dt) || !std::isfinite(extra) || dt <= 0.0) {
      return;
    }

    // update-delta units per real second (time warp aware); averaged so the
    // per-frame noise does not move early clicks around
    if (lastReal > 0.0) {
      double realDt = realNow - lastReal;
      if (realDt > 1e-5 && realDt < kMaxFrameSeconds) {
        double ratio = dt / realDt;
        if (std::isfinite(ratio) && ratio > 0.0) {
          if (timeScaleSamples < 16) {
            timeScaleSamples++;
            timeScale += (ratio - timeScale) / timeScaleSamples;
          } else {
            timeScale += kTimeScaleGain * (ratio - timeScale);
          }
        }
      }
    }
    lastReal = realNow;

    if (!valid || dt > kMaxFrameSeconds || warm == 0 || dtSmooth <= 0.0) {
      if (warm == 0 || dtSmooth <= 0.0) {
        warm = 1;
        dtSmooth = dt;
      }
      restart(extra);
      return;
    }

    // time GD really simulated this frame (always whole steps)
    double simulated = prevExtra + dt - extra;
    double errPrev = prevExtra - lock;
    prevExtra = extra;
    bool wasRegular = regular;

    if (warm < kWarmup) {
      warm++;
      dtSmooth += (dt - dtSmooth) / warm;
      lock = extra;
      offGrid = 0;
      offGridSum = 0.0;
    } else {
      track(dt, extra, quantum, simulated, errPrev);
    }

    // Output: the smoothed clock, or m_extraDelta when the timing is really
    // irregular. The offset from the active target decays, so a switch
    // between the two blends instead of jumping.
    double oldTarget = wasRegular ? lock : extra;
    double newTarget = regular ? lock : extra;
    outOffset = (oldTarget + outOffset - newTarget) * (1.0 - kOutputBlend);
    double limit = std::max(2.0 * quantum, 1.5 * dtSmooth);
    if (!std::isfinite(outOffset) || std::abs(outOffset) > limit) {
      outOffset = 0.0;
    }
    phase = newTarget + outOffset;
  }

private:
  void restart(double extra) {
    lock = extra;
    phase = extra;
    outOffset = 0.0;
    prevExtra = extra;
    offGrid = 0;
    offGridSum = 0.0;
    valid = true;
  }

  void resetWindow() {
    winSum = 0.0;
    winIntervals = 0.0;
    winFrames = 0;
    halfSum = 0.0;
    halfIntervals = 0.0;
    corrSum = 0.0;
    varSum = 0.0;
  }

  // The window ran steadily at 60 or 120 frames per real second: vsync or a
  // frame cap. Noise there can be correlated from frame to frame, which the
  // test below would take for real variation.
  bool atCommonRate() const {
    if (!timeScaleReady() || winFrames < kWindow) {
      return false;
    }
    double first = halfSum / std::max(halfIntervals, 1.0) / timeScale;
    double second = (winSum - halfSum) /
                    std::max(winIntervals - halfIntervals, 1.0) / timeScale;
    auto runsAt = [&](double rate) {
      return std::abs(first * rate - 1.0) < kCommonRateRel &&
             std::abs(second * rate - 1.0) < kCommonRateRel;
    };
    return runsAt(60.0) || runsAt(120.0);
  }

  // Timestamp noise: consecutive deviations are anti-correlated. Real
  // variation (uncapped, no vsync) is not, and must not be smoothed.
  void judgeRegularity() {
    double quiet = winFrames * std::pow(kQuietDeviation * dtSmooth, 2.0);
    double corr = corrSum / std::max(varSum, 1e-30);
    double threshold = regular ? kNoiseCorr : kNoiseCorr - kNoiseHysteresis;
    regular = kAlwaysOnRefresh || varSum < quiet || corr <= threshold ||
              atCommonRate();
  }

  void track(double dt, double extra, double quantum, double simulated,
             double errPrev) {
    // window statistics (a missed refresh counts as several intervals)
    double rawIntervals = 1.0;
    if (dt > kHitchFactor * dtSmooth) {
      rawIntervals = std::round(dt / dtSmooth);
    }
    winSum += dt;
    winIntervals += rawIntervals;
    winFrames++;
    if (winFrames == kWindow / 2) {
      halfSum = winSum;
      halfIntervals = winIntervals;
    }
    // deviation from a short local mean: slow VRR drift is removed, the
    // frame-to-frame structure is kept
    double devRaw = dt / rawIntervals - dtSmooth;
    double dev = devRaw - devMean;
    devMean += 0.2 * (devRaw - devMean);
    corrSum += dev * devPrev;
    varSum += dev * dev;
    devPrev = dev;
    if (lastWindow <= 0.0 && winFrames == kEarlyVerdict) {
      judgeRegularity();
    }

    // Display intervals presented this frame. GRID reads them off the
    // smoothed timeline (one timestamp of noise); FREE off the raw delta
    // (two timestamps of noise), so it needs a clear margin.
    double n;
    if (grid) {
      double span = (dt + errPrev) / dtSmooth;
      n = span < kMissedRefresh ? 1.0 : std::max(1.0, std::round(span));
    } else {
      n = rawIntervals;
    }

    // the same multiple over and over: the rate itself changed (e.g. a
    // 144 Hz display now capped at 72), not a series of missed refreshes
    if (n >= 2.0 && n == multN) {
      multRun++;
    } else if (n >= 2.0) {
      multN = n;
      multRun = 1;
    } else {
      multRun = 0;
      multN = 0.0;
    }
    if (multRun >= kMultipleRun) {
      dtSmooth *= multN;
      n = 1.0;
      multRun = 0;
      multN = 0.0;
      grid = false;
      lastWindow = 0.0;
    }

    if (n > kMaxIntervals) {
      // nothing like the estimate: learn the interval again
      warm = 0;
      dtSmooth = 0.0;
      lock = extra;
      grid = false;
      valid = false;
      return;
    }

    lock += n * dtSmooth - simulated;
    double err = extra - lock;
    double band = kGridTolerance * dtSmooth;
    if (grid) {
      if (std::abs(err) <= band) {
        offGrid = 0;
        offGridSum = 0.0;
        lock += kPhaseGain * err;
        dtSmooth += kPeriodGain * err / n;
      } else {
        // outliers never steer the estimate; a run of them re-locks
        lock += kPhaseGain * std::clamp(err, -band, band);
        offGridSum += dt / rawIntervals;
        if (++offGrid >= kOffGridReset) {
          double observed = offGridSum / offGrid;
          lock = extra;
          offGrid = 0;
          offGridSum = 0.0;
          reseeds += 2;
          if (std::abs(observed - dtSmooth) > band) {
            // the interval itself changed: take the new one at once
            dtSmooth = observed;
            grid = false;
          } else if (reseeds >= 3) {
            grid = false; // keeps failing: not a fixed grid after all
          }
        }
      }
    } else {
      if (std::abs(dt - n * dtSmooth) <= band) {
        dtSmooth += kIntervalGain * (dt / n - dtSmooth);
        // second-order term: an EMA alone lags a VRR ramp, and that lag
        // would pile up as a steady offset between drawn and game time
        dtSmooth += kFreePeriodGain * std::clamp(err, -band, band) / n;
        offGrid = 0;
        offGridSum = 0.0;
      } else {
        // several frames in a row off the grid: the refresh rate or frame
        // cap changed. Re-seed from their mean, not from one noisy delta.
        offGridSum += dt;
        if (++offGrid >= kOffGridReset) {
          dtSmooth = offGridSum / offGrid;
          offGrid = 0;
          offGridSum = 0.0;
        }
      }
      lock += kPhaseGain * err;
    }
    double limit = std::max(2.0 * quantum, 1.5 * dtSmooth);
    if (!std::isfinite(lock) || std::abs(extra - lock) > limit) {
      lock = extra;
    }

    if (winFrames >= kWindow) {
      double mean = winSum / winIntervals;
      // the two halves must agree as well: a VRR sweep can give two
      // consecutive windows the same mean, never two flat halves
      double first = halfSum / std::max(halfIntervals, 1.0);
      double second =
          (winSum - halfSum) / std::max(winIntervals - halfIntervals, 1.0);
      double spread = std::abs(first - second) / mean;
      judgeRegularity();
      if (lastWindow > 0.0) {
        double rel = std::abs(mean - lastWindow) / lastWindow;
        if (!grid && regular && rel < kStableRel && spread < kStableRel) {
          grid = true;
          dtSmooth = mean;
          reseeds = 0;
        } else if (grid &&
                   (rel > kDriftRel || spread > kDriftRel || !regular)) {
          grid = false;
        }
      }
      lastWindow = mean;
      resetWindow();
      if (reseeds > 0) {
        reseeds--;
      }
    }
  }
};

// Degrees, wrapped into (-180, 180].
static double wrapDegrees(double deg) {
  deg = std::fmod(deg, 360.0);
  if (deg > 180.0)
    deg -= 360.0;
  else if (deg <= -180.0)
    deg += 360.0;
  return deg;
}

static void extrapolatePushButton(PlayerObject *player, PlayerButton button) {
  player->pushButton(button);
}

static void extrapolateReleaseButton(PlayerObject *player,
                                     PlayerButton button) {
  player->releaseButton(button);
}

// Platformer levels: the icon can be predicted with a simulated copy of the
// player, like in the other levels, or simply by letting it go on the way it
// moved in the last steps. The copy knows jumps, landings and walls exactly,
// but not everything a platformer level can do (it does not ride on a moving
// platform, for example). Both are compared with where GD really put the
// player, and the one that was closer lately is drawn.
struct PlatformerChoice {
  static constexpr int kWarmup = 30;       // steps compared before a choice
  static constexpr float kMemory = 0.08f;  // weight of the newest step
  static constexpr float kFarthest = 10.f; // one teleport is not everything

  struct Guess {
    uint64_t step = 0; // the step both were predicted for, 0: none
    uint32_t epoch = 0;
    int buttons = 0;
    bool hasFull = false;
    CCPoint full = {0, 0};
    CCPoint simple = {0, 0};
  };
  // A step is complete, and compared, only when the next one starts. By then
  // that next one has been predicted already, so each has its own place.
  std::array<Guess, 4> guesses{};

  float fullOff = 0.f; // recent distance to the real position
  float simpleOff = 0.f;
  int compared = 0;
  bool useFull = false;

  static float distance(CCPoint a, CCPoint b) {
    float d = std::hypot(a.x - b.x, a.y - b.y);
    return std::isfinite(d) ? std::min(d, kFarthest) : kFarthest;
  }

  Guess &at(uint64_t step) { return guesses[step % guesses.size()]; }

  void guessSimple(uint64_t step, uint32_t epoch, int buttons, CCPoint pos) {
    Guess &guess = at(step);
    if (guess.step != step || guess.epoch != epoch ||
        guess.buttons != buttons) {
      guess = Guess();
      guess.step = step;
      guess.epoch = epoch;
      guess.buttons = buttons;
    }
    guess.simple = pos;
  }

  void guessFull(uint64_t step, CCPoint pos) {
    Guess &guess = at(step);
    if (guess.step == step) {
      guess.full = pos;
      guess.hasFull = true;
    }
  }

  // Once GD has really done the step. False when there was nothing to compare.
  bool judge(CCPoint real, uint64_t nowStep, uint32_t nowEpoch,
             int nowButtons) {
    Guess &guess = at(nowStep);
    bool usable = nowStep != 0 && guess.step == nowStep && guess.hasFull &&
                  guess.epoch == nowEpoch && guess.buttons == nowButtons;
    guess.step = 0;
    if (!usable) {
      return false;
    }
    fullOff += kMemory * (distance(real, guess.full) - fullOff);
    simpleOff += kMemory * (distance(real, guess.simple) - simpleOff);
    compared = std::min(compared + 1, kWarmup);
    if (compared >= kWarmup) {
      // a little in favour of the one in use, so they do not take turns
      useFull = fullOff <= simpleOff + (useFull ? 0.1f : 0.01f);
    }
    return true;
  }
};

struct PlayerState {
  // On a slope that moves along with the player the icon keeps its height.
  // The prediction does not move the slope and would slide down on it. This
  // counts the physics steps on a slope in which the height did not change.
  static constexpr int kLevelOnSlope = 3; // steps before the height is kept
  int levelOnSlope = 0;
  float slopeY = 0.f;

  bool isLevel(PlayerObject *player) const {
    return player->m_isOnSlope && !player->m_isSideways &&
           std::fabs(player->getPositionY() - slopeY) < 0.01f;
  }

  // at the start of each real physics step
  void noteSlope(PlayerObject *player) {
    levelOnSlope =
        isLevel(player) ? std::min(levelOnSlope + 1, kLevelOnSlope) : 0;
    slopeY = player->getPositionY();
  }

  // for the draw: still so after the last step?
  bool keepsHeight(PlayerObject *player) const {
    return levelOnSlope >= kLevelOnSlope && isLevel(player);
  }

  PlatformerChoice choice;
  CCPoint lastPos = {0, 0};
  CCPoint lastVel = {0, 0};
  CCPoint prevVel = {0, 0};
  float lastRot = 0;
  double lastTime = 0;
  double prevTime = 0;
  float lastDt = 0;
  int lastSteps = 0;
  int steps = 0;
  double prog = 0;
  double tickTime = 0;
  // the last prediction ran into a hazard or a wall (prediction check only)
  bool hitAhead = false;

  // Where the prediction went, one entry per simulated piece (a physics step,
  // or less at a click and at the end): the camera is stepped along it.
  struct PathPoint {
    CCPoint pos;
    CCPoint robPos;
    double frames;
    int cameraCue; // what a teleport portal passed here does to the camera
  };
  std::array<PathPoint, 48> path{};
  int pathCount = 0;

  // Where the predicted wave changed direction, as offsets from the real
  // position: the drawn trail turns there instead of cutting the corner.
  std::array<CCPoint, 8> turns{};
  int turnCount = 0;

  // Platformer levels: where the last two whole physics steps started (see
  // platformerSteps).
  CCPoint stepStart = {0, 0};
  CCPoint prevStepStart = {0, 0};
  int stepStarts = 0;

  // icon angular velocity over the last frame's physics steps, degrees per
  // update-delta second (used for visual rotation extrapolation only)
  double angVel = 0.0;
  bool angVelValid = false;

  // Icon angle at the start of the last two physics steps and their lengths
  // (frames at 60 fps, like update's dt). Kept across frames.
  float stepRot = 0;
  float stepDt = 0;
  float prevStepRot = 0;
  float prevStepDt = 0;
  // angular velocity of the step before the last one (cube, ball, wave, robot
  // and spider only; angVel then holds the last step's)
  double prevAngVel = 0.0;
  bool smoothRotation = false; // which of the two estimates angVel holds

  // Prediction check (debug setting). realSteps counts the real player's
  // physics steps; inputEpoch changes when a step was not a whole one, and
  // holding is compared too, so a prediction is never compared with a path a
  // later click changed. predicted[] holds, per future step, the position the drawn
  // prediction gave it.
  struct PredictedStep {
    uint64_t step = 0;
    uint32_t epoch = 0;
    int ahead = 0; // how many steps ahead it was predicted
    float drawn = 1.f; // how much of the step the prediction covered
    bool holding = false;
    CCPoint pos = {0, 0};
  };
  uint64_t realSteps = 0;
  double simulated = 0.0; // seconds of physics so far
  uint32_t inputEpoch = 0;
  std::array<PredictedStep, 64> predicted{};
};

// Prediction check: how far the drawn prediction was from where GD really
// put the player once its physics reached the same step. Only reads, and only
// when the "prediction-check" setting is on; the results go to the Geode log.
struct PredictionCheckStats {
  struct Mode {
    uint64_t samples = 0;
    double sumError = 0.0;
    double maxError = 0.0;
    double maxErrorX = 0.0;
    uint64_t overHalf = 0;
    uint64_t over2 = 0;
  };
  static constexpr std::array<const char *, 8> kModes = {
      "cube", "ship", "ball", "ufo", "wave", "robot", "spider", "swing"};
  std::array<Mode, 8> modes{};
  // what happened to the predictions, to tell "no error" from "not measured"
  uint64_t realSteps = 0;
  uint64_t recorded = 0;
  uint64_t skippedInput = 0;
  // Those skipped steps: how far the icon had to be put right because the
  // click came after it was drawn. No error, but what a fast clicker sees.
  uint64_t corrections = 0, clicks = 0;
  double correctionSum = 0.0, correctionMax = 0.0;
  bool wasHolding = false;
  int logged = 0;
  bool platformer = false;
  uint64_t choices = 0, fullDrawn = 0; // see PlatformerChoice
  double fullSum = 0.0, simpleSum = 0.0;

  void report(const char *when) {
    if (realSteps > 0) {
      log::info("Prediction check ({}{}): {} physics steps, {} predicted, {} "
                "skipped because of a click",
                when, platformer ? ", platformer" : "", realSteps, recorded,
                skippedInput);
      if (corrections > 0) {
        log::info("Click check: {} presses and releases, {} of the drawn steps "
                  "put right after one, by {:.2f} units on average (max {:.2f})",
                  clicks, corrections, correctionSum / corrections,
                  correctionMax);
      }
      if (platformer) {
        double compared = static_cast<double>(std::max<uint64_t>(choices, 1));
        log::info("Platformer check: {} steps compared, full prediction off by "
                  "{:.3f} units on average, simple one by {:.3f}, full one "
                  "drawn in {}",
                  choices, fullSum / compared, simpleSum / compared, fullDrawn);
      }
      for (size_t i = 0; i < modes.size(); ++i) {
        const auto &m = modes[i];
        if (m.samples > 0) {
          log::info("Prediction check   {}: {} compared, mean error {:.3f}, "
                    "max {:.2f} at x={:.0f}, over 0.5 unit: {}, over 2 "
                    "units: {}",
                    kModes[i], m.samples,
                    m.sumError / static_cast<double>(m.samples), m.maxError,
                    m.maxErrorX, m.overHalf, m.over2);
        }
      }
    }
    *this = PredictionCheckStats();
  }
};
static PredictionCheckStats g_checkStats;

// Prediction check: per stretch of the level, how fast the drawn icon and
// camera run ahead compared with how fast they really move. Equal numbers
// mean a full lead; a smaller "drawn" one means the lead shrank there.
struct LeadCheck {
  static constexpr float kStretch = 300.f; // units
  int index = -1;
  int logged = 0;
  bool hasLast = false;
  CCPoint lastIcon = {0, 0};
  CCPoint lastCam = {0, 0};
  uint64_t frames = 0, hitsAhead = 0, cameraOff = 0;
  double lead = 0, iconX = 0, iconY = 0, camX = 0, camY = 0;
  double time = 0, realIconX = 0, realIconY = 0, realCamX = 0, realCamY = 0;

  void flush() {
    if (frames > 0 && lead > 0.0 && time > 0.0 && logged < 200) {
      logged++;
      log::info("Lead check x={:.0f}: {} frames, lead {:.2f} ms | icon speed "
                "x {:.0f} (real {:.0f}), y {:.0f} (real {:.0f}) | camera x "
                "{:.0f} (real {:.0f}), y {:.0f} (real {:.0f}) | hits "
                "ahead {}, camera not moved {}",
                index * kStretch, frames, 1000.0 * lead / frames, iconX / lead,
                realIconX / time, iconY / lead, realIconY / time, camX / lead,
                realCamX / time, camY / lead, realCamY / time, hitsAhead,
                cameraOff);
    }
    int keepLogged = logged;
    int keepIndex = index;
    bool keepLast = hasLast;
    CCPoint icon = lastIcon;
    CCPoint cam = lastCam;
    *this = LeadCheck();
    logged = keepLogged;
    index = keepIndex;
    hasLast = keepLast;
    lastIcon = icon;
    lastCam = cam;
  }

  void reset() {
    flush();
    *this = LeadCheck();
  }

  void addFrame(CCPoint icon, CCPoint drawnIcon, CCPoint cam, CCPoint drawnCam,
                double advance, double frameDt, bool hitAhead, bool camMoved) {
    int now = static_cast<int>(std::floor(icon.x / kStretch));
    if (now != index) {
      flush();
      index = now;
    }
    if (hasLast) {
      realIconX += std::fabs(icon.x - lastIcon.x);
      realIconY += std::fabs(icon.y - lastIcon.y);
      realCamX += std::fabs(cam.x - lastCam.x);
      realCamY += std::fabs(cam.y - lastCam.y);
      time += frameDt;
    }
    hasLast = true;
    lastIcon = icon;
    lastCam = cam;
    frames++;
    lead += advance;
    iconX += std::fabs(drawnIcon.x - icon.x);
    iconY += std::fabs(drawnIcon.y - icon.y);
    camX += std::fabs(drawnCam.x - cam.x);
    camY += std::fabs(drawnCam.y - cam.y);
    if (hitAhead) hitsAhead++;
    if (!camMoved) cameraOff++;
  }
};
static LeadCheck g_leadCheck;

// Prediction check, camera part: where the prediction put the camera one
// physics step ahead, against where GD really moved it. Reads only.
struct CameraCheck {
  uint64_t step = 0;
  CCPoint expected = {0, 0};
  uint64_t samples = 0, overHalf = 0;
  double sumX = 0, sumY = 0, maxX = 0, maxY = 0;
  float maxYAt = 0;

  void predicted(uint64_t atStep, CCPoint from, CCPoint to, double scale) {
    if (step == atStep) {
      return;
    }
    step = atStep;
    expected = from + (to - from) * static_cast<float>(scale);
  }

  void compare(uint64_t realStep, CCPoint cam) {
    if (step == 0 || step != realStep) {
      return;
    }
    step = 0;
    double dx = std::fabs(static_cast<double>(cam.x) - expected.x);
    double dy = std::fabs(static_cast<double>(cam.y) - expected.y);
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
      return;
    }
    samples++;
    sumX += dx;
    sumY += dy;
    maxX = std::max(maxX, dx);
    if (dy > maxY) {
      maxY = dy;
      maxYAt = cam.x;
    }
    if (dx > 0.5 || dy > 0.5) {
      overHalf++;
    }
  }

  void report() {
    if (samples > 0) {
      log::info("Camera check: {} steps, average error x {:.3f} y {:.3f}, "
                "worst x {:.2f} y {:.2f} (at camera x={:.0f}), over 0.5: {}",
                samples, sumX / samples, sumY / samples, maxX, maxY, maxYAt,
                overHalf);
    }
    *this = CameraCheck();
  }
};

static CameraCheck g_cameraCheck;

// Objects moved by triggers. GD moves them once per physics step, while the
// icon and the camera are drawn ahead of that step: an object that travels
// with the player ("lock to player") would slip back on screen and catch up
// again with every step. What GD moved in the last step is noted here (read
// only), and for the draw the visible objects are moved ahead like the camera.
struct ObjectMotion {
  // How the transition of a mirror portal draws the level: everything is on
  // its way (turn: 0 to 1) to its mirror image around the middle of the
  // screen. The same calculation as in GD's update / screenFlipObject.
  struct MirrorView {
    double turn = 0.0;
    double center = 0.0;

    double offset(double x) const { return 2.0 * turn * (center - x); }
  };

  // Groups can hold tens of thousands of objects, nearly all of them off
  // screen. Only the visible ones matter here, so those are remembered, and
  // of the others only a part is looked at in each physics step. An object
  // that comes on screen is found within kParts steps (17 ms).
  struct Search {
    static constexpr uint32_t kParts = 4;
    static constexpr uint32_t kAtLeast = 64;
    std::vector<uint8_t> listed; // by index: remembered as visible
    uint32_t next = 0;           // where the search goes on

    static GameObject *at(CCArray *objects, uint32_t index) {
      return static_cast<GameObject *>(objects->data->arr[index]);
    }

    static bool onScreen(GameObject *object) {
      return object && object->isVisible() && object->getParent();
    }

    void restart(uint32_t count) {
      listed.assign(count, 0);
      next = 0;
    }

    // Looks at `parts` parts of the objects that are not remembered yet.
    template <class Found>
    void run(CCArray *objects, uint64_t parts, Found &&found) {
      auto count = static_cast<uint32_t>(listed.size());
      if (count == 0) {
        return;
      }
      uint64_t part = std::max(kAtLeast, count / kParts + 1);
      auto left = static_cast<uint32_t>(std::min<uint64_t>(
          count, part * std::min<uint64_t>(parts, kParts)));
      for (; left > 0; --left) {
        uint32_t index = next;
        next = next + 1 < count ? next + 1 : 0;
#if defined(__clang__) || defined(__GNUC__)
        // most of the time goes into waiting for memory: ask for the parts of
        // an object that onScreen() reads early (only a hint to the processor)
        constexpr uint32_t kEarly = 12;
        if (index + kEarly < count && !listed[index + kEarly]) {
          auto *early = reinterpret_cast<const char *>(
              objects->data->arr[index + kEarly]);
          __builtin_prefetch(early);
          __builtin_prefetch(early + 0xd8);
          __builtin_prefetch(early + 0x11e);
        }
#endif
        if (listed[index]) {
          continue;
        }
        GameObject *object = at(objects, index);
        if (onScreen(object)) {
          listed[index] = 1;
          found(index, object);
        }
      }
    }
  };

  struct Group {
    Ref<CCArray> objects;
    uint64_t step = 0;
    double x = 0, y = 0;         // moved in that step
    double prevX = 0, prevY = 0; // and in the one before it
    Search search;
    std::vector<uint32_t> visible; // indices, as of `searched`
    uint64_t searched = 0;         // the step of the last search

    void findVisible(uint64_t now) {
      uint32_t count = objects->count();
      uint64_t parts = now - searched;
      if (searched == 0 || parts >= Search::kParts ||
          search.listed.size() != count) {
        search.restart(count);
        visible.clear();
        parts = Search::kParts; // look at all of them
      }
      if (parts == 0) {
        return;
      }
      size_t kept = 0;
      for (uint32_t index : visible) {
        if (Search::onScreen(Search::at(objects, index))) {
          visible[kept++] = index;
        } else {
          search.listed[index] = 0;
        }
      }
      visible.resize(kept);
      search.run(objects, parts, [this](uint32_t index, GameObject *) {
        visible.push_back(index);
      });
      searched = now;
    }
  };
  // one axis of something the objects can be locked to
  struct Leader {
    double step = 0;  // moved in the last physics step
    double prev = 0;  // and in the one before it
    double ahead = 0; // how far ahead it is drawn in this frame
  };
  struct Shifted {
    GameObject *object;
    CCPoint position;
  };

  struct Rotated {
    CCSprite *sprite;
    float x, y;
  };
  using Scaled = Rotated;

  // Rotate, follow and scale triggers move every object of a group in its own
  // way, so there each visible object is followed by itself: what the last two
  // steps did to it. Only groups such a trigger works on right now.
  struct Track {
    uint32_t index = 0; // in its group
    double x = 0, y = 0;
    float angle = 0;
    bool owner = false; // an object can be in two of these groups
    float moveX = 0, moveY = 0, turn = 0;
    float prevX = 0, prevY = 0, prevTurn = 0;
    float scaleX = 1, scaleY = 1; // its size, and how much that changed
    float growX = 0, growY = 0, prevGrowX = 0, prevGrowY = 0;
  };
  struct TrackedGroup {
    Ref<CCArray> objects;
    Search search;
    std::vector<Track> tracks; // only the visible ones
    uint64_t step = 0;
  };

  std::unordered_map<CCArray *, Group> groups;
  std::vector<Group *> moving; // the groups moved in the last step
  std::unordered_map<CCArray *, TrackedGroup> trackedGroups;
  std::vector<TrackedGroup *> tracked; // the ones followed in the last step
  std::vector<uint32_t> followedIn; // by object ID: the last step that did
  std::vector<Shifted> shifted;
  std::vector<Rotated> rotated;
  std::vector<Scaled> scaled;
  uint64_t step = 1;
  bool hasLast = false;
  CCPoint lastPlayer = {0, 0}, lastCamera = {0, 0};
  Leader playerX, playerY, cameraX, cameraY;

  void clear() {
    moving.clear();
    groups.clear();
    tracked.clear();
    trackedGroups.clear();
    std::fill(followedIn.begin(), followedIn.end(), 0u);
    hasLast = false;
    playerX = playerY = cameraX = cameraY = Leader();
  }

  void beginStep(CCPoint player, CCPoint camera) {
    moving.clear();
    tracked.clear();
    step++;
    auto advance = [this](Leader &leader, float now, float before) {
      leader.prev = leader.step;
      leader.step = hasLast ? static_cast<double>(now) - before : 0.0;
    };
    advance(playerX, player.x, lastPlayer.x);
    advance(playerY, player.y, lastPlayer.y);
    advance(cameraX, camera.x, lastCamera.x);
    advance(cameraY, camera.y, lastCamera.y);
    lastPlayer = player;
    lastCamera = camera;
    hasLast = true;
  }

  void record(CCArray *objects, double dx, double dy) {
    if (!objects || (dx == 0.0 && dy == 0.0)) {
      return;
    }
    auto &group = groups[objects];
    if (group.step == step) {
      group.x += dx;
      group.y += dy;
      return;
    }
    if (!group.objects) {
      group.objects = objects;
    }
    bool continuing = group.step + 1 == step;
    group.prevX = continuing ? group.x : 0.0;
    group.prevY = continuing ? group.y : 0.0;
    group.x = dx;
    group.y = dy;
    group.step = step;
    moving.push_back(&group);
  }

  bool isFollowed(GameObject *object) const {
    auto id = static_cast<size_t>(object->m_uniqueID);
    return id < followedIn.size() &&
           followedIn[id] == static_cast<uint32_t>(step);
  }

  // marks the object as followed in this step, false if it already is or if
  // it has no usable ID
  bool claim(GameObject *object) {
    constexpr size_t kMaxID = 4'000'000;
    if (object->m_uniqueID < 0) {
      return false;
    }
    auto id = static_cast<size_t>(object->m_uniqueID);
    if (id >= kMaxID) {
      return false;
    }
    if (id >= followedIn.size()) {
      followedIn.resize(std::min(kMaxID, id + id / 4 + 1024), 0u);
    }
    if (followedIn[id] == static_cast<uint32_t>(step)) {
      return false;
    }
    followedIn[id] = static_cast<uint32_t>(step);
    return true;
  }

  // Called after GD has done the step: notes what it did to the objects of a
  // group with a running rotate, follow or scale trigger. Reads only.
  void follow(CCArray *objects) {
    if (!objects || objects->count() == 0) {
      return;
    }
    auto &group = trackedGroups[objects];
    if (group.step == step) {
      return;
    }
    if (!group.objects) {
      group.objects = objects;
    }
    bool continuing = group.step + 1 == step;
    group.step = step;
    uint32_t count = objects->count();
    uint64_t parts = 1;
    if (!continuing || group.search.listed.size() != count) {
      group.search.restart(count);
      group.tracks.clear();
      parts = Search::kParts; // look at all of them
    }
    // (GD updates m_scaleX / m_scaleY in every step, the sprite's own scale
    // only once per frame)
    auto note = [](Track &track, GameObject *object) {
      track.x = object->m_positionX;
      track.y = object->m_positionY;
      track.angle = object->getRotationX();
      track.scaleX = object->m_scaleX;
      track.scaleY = object->m_scaleY;
    };
    size_t kept = 0;
    for (size_t i = 0; i < group.tracks.size(); ++i) {
      Track track = group.tracks[i];
      GameObject *object = Search::at(objects, track.index);
      if (!Search::onScreen(object)) {
        group.search.listed[track.index] = 0;
        continue;
      }
      Track before = track;
      note(track, object);
      track.prevX = track.moveX;
      track.prevY = track.moveY;
      track.prevTurn = track.turn;
      track.moveX = static_cast<float>(track.x - before.x);
      track.moveY = static_cast<float>(track.y - before.y);
      track.turn = track.angle - before.angle;
      track.prevGrowX = track.growX;
      track.prevGrowY = track.growY;
      track.growX = track.scaleX - before.scaleX;
      track.growY = track.scaleY - before.scaleY;
      track.owner = claim(object);
      group.tracks[kept++] = track;
    }
    group.tracks.resize(kept);
    // first seen: until the next step these are drawn like before
    group.search.run(objects, parts, [&](uint32_t index, GameObject *object) {
      Track track;
      track.index = index;
      note(track, object);
      group.tracks.push_back(track);
    });
    tracked.push_back(&group);
  }

  // How far ahead a group is drawn on one axis. A group that moves like the
  // player or the camera stays exactly with it. Any other movement goes on as
  // long as it is steady: a jump or a move that just started is not continued,
  // and never for more than two steps, so a move that ends hardly overshoots.
  // `locked` is set when it moves with one of them.
  static double ahead(double moved, double before, const Leader &player,
                      const Leader &camera, double steps,
                      bool *locked = nullptr) {
    const Leader *leader = nullptr;
    double rest = moved;
    for (auto *candidate : {&player, &camera}) {
      double left = moved - candidate->step;
      if (std::fabs(left) < 0.5 * std::fabs(moved) &&
          std::fabs(left) + 0.001 < std::fabs(rest)) {
        leader = candidate;
        rest = left;
      }
    }
    if (leader && locked) {
      *locked = true;
    }
    double restBefore = leader ? before - leader->prev : before;
    double steady = 0.0;
    if (rest * restBefore > 0.0) {
      steady = std::fabs(rest) < std::fabs(restBefore) ? rest : restBefore;
    }
    return (leader ? leader->ahead : 0.0) + steady * std::min(steps, 2.0);
  }

  // Turns a sprite for the draw only. CCSprite's setters skip GameObject's,
  // which would touch the hitbox.
  void turnSprite(CCSprite *sprite, float angle) {
    rotated.push_back({sprite, sprite->getRotationX(), sprite->getRotationY()});
    sprite->CCSprite::setRotationX(rotated.back().x + angle);
    sprite->CCSprite::setRotationY(rotated.back().y + angle);
  }

  // The size on one axis after `steps` more steps, compared with now.
  static float growth(float size, float grow, float before, double steps) {
    if (!(grow * before > 0.f) || std::fabs(size) < 0.01f) {
      return 1.f;
    }
    float steady = std::fabs(grow) < std::fabs(before) ? grow : before;
    float ratio =
        1.f + steady * static_cast<float>(std::min(steps, 2.0)) / size;
    // a jump to another size is no growth
    return std::isfinite(ratio) && ratio > 0.8f && ratio < 1.25f ? ratio : 1.f;
  }

  // CCSprite's setters again: the drawing only, not the hitbox
  void scaleSprite(CCSprite *sprite, float x, float y) {
    scaled.push_back({sprite, sprite->getScaleX(), sprite->getScaleY()});
    sprite->CCSprite::setScaleX(scaled.back().x * x);
    sprite->CCSprite::setScaleY(scaled.back().y * y);
  }

  // How far a solid object moves in one step, for an icon that is about to
  // reach it. False when it turns or follows something.
  bool stepOf(GJBaseGameLayer *layer, GameObject *object, CCPoint &out) {
    out = CCPoint(0.f, 0.f);
    if (!tracked.empty() && isFollowed(object)) {
      return false;
    }
    if (moving.empty() || !object->m_groups) {
      return true;
    }
    int count = std::min<int>(object->m_groupCount, 10);
    for (int i = 0; i < count; ++i) {
      auto it = groups.find(phys::getGroup(layer, (*object->m_groups)[i]));
      if (it == groups.end() || it->second.step != step) {
        continue;
      }
      const Group &group = it->second;
      auto steady = [](double a, double b) {
        return a * b > 0.0 ? (std::fabs(a) < std::fabs(b) ? a : b) : 0.0;
      };
      out.x += static_cast<float>(steady(group.x, group.prevX));
      out.y += static_cast<float>(steady(group.y, group.prevY));
    }
    return true;
  }

  void shiftTracked(double steps, double xScale) {
    for (auto *group : tracked) {
      CCArray *objects = group->objects;
      uint32_t count = objects->count();
      for (const Track &track : group->tracks) {
        if (!track.owner || track.index >= count) {
          continue;
        }
        GameObject *object = Search::at(objects, track.index);
        if (!Search::onScreen(object)) {
          continue;
        }
        double x = ahead(track.moveX, track.prevX, playerX, cameraX, steps);
        double y = ahead(track.moveY, track.prevY, playerY, cameraY, steps);
        if (std::isfinite(x) && std::isfinite(y) &&
            (std::fabs(x) >= 0.01 || std::fabs(y) >= 0.01)) {
          CCPoint position = object->getPosition();
          shifted.push_back({object, position});
          object->GameObject::setPosition(
              {position.x + static_cast<float>(x * xScale),
               position.y + static_cast<float>(y)});
        }

        float growX = growth(track.scaleX, track.growX, track.prevGrowX, steps);
        float growY = growth(track.scaleY, track.growY, track.prevGrowY, steps);
        if (!object->m_hasFollower && (std::fabs(growX - 1.f) > 0.0002f ||
                                       std::fabs(growY - 1.f) > 0.0002f)) {
          scaleSprite(object, growX, growY);
          if (object->m_glowSprite) {
            scaleSprite(object->m_glowSprite, growX, growY);
          }
          if (object->m_colorSprite && !object->m_colorSpriteLocked) {
            scaleSprite(object->m_colorSprite, growX, growY);
          }
        }

        // a turn that goes on (not a snap), and not while a mirror portal
        // turns everything over
        if (xScale != 1.0 || !(track.turn * track.prevTurn > 0.f) ||
            object->m_hasFollower) {
          continue;
        }
        float steady = std::fabs(track.turn) < std::fabs(track.prevTurn)
                           ? track.turn
                           : track.prevTurn;
        float angle = steady * static_cast<float>(std::min(steps, 2.0));
        if (std::fabs(steady) > 30.f || std::fabs(angle) < 0.02f) {
          continue;
        }
        turnSprite(object, angle);
        // the sprites GD turns together with the object
        if (object->m_glowSprite) {
          turnSprite(object->m_glowSprite, angle);
        }
        if (object->m_colorSprite && !object->m_colorSpriteLocked) {
          turnSprite(object->m_colorSprite, angle);
        }
      }
    }
  }

  // The mirror portal's transition moves every active object towards its
  // mirrored place, depending on the camera and on how far the transition is.
  // GD did that for the last physics step; this brings the objects to where
  // they belong for the camera and the transition the frame is drawn with.
  void mirror(const auto &objects, int count,
              const MirrorView &real, const MirrorView &drawn) {
    size_t size = std::min(objects.size(),
                           static_cast<size_t>(std::max(count, 0)));
    for (size_t i = 0; i < size; ++i) {
      GameObject *object = objects[i];
      if (!object || !object->isVisible() || !object->getParent()) {
        continue;
      }
      CCPoint position = object->getPosition();
      double x = object->m_positionX; // its place in the level, not mirrored
      double before = real.offset(x);
      // the few objects GD leaves out of the transition stay out of it
      if (std::fabs(position.x - x) < 0.01 && std::fabs(before) > 1.0) {
        continue;
      }
      double move = drawn.offset(x) - before;
      if (!std::isfinite(move) || std::fabs(move) < 0.01) {
        continue;
      }
      shifted.push_back({object, position});
      object->GameObject::setPosition(
          {position.x + static_cast<float>(move), position.y});
    }
  }

  // xScale: how the mirror transition draws a movement to the right, from 1
  // (as it is) to -1 (fully mirrored)
  // light: only what moves with the player or the camera (see LoadGuard)
  void shift(CCPoint playerAhead, CCPoint cameraAhead, double steps,
             double xScale, bool light) {
    playerX.ahead = playerAhead.x;
    playerY.ahead = playerAhead.y;
    cameraX.ahead = cameraAhead.x;
    cameraY.ahead = cameraAhead.y;
    shiftTracked(steps, xScale);
    for (auto *group : moving) {
      bool locked = false;
      double x =
          ahead(group->x, group->prevX, playerX, cameraX, steps, &locked);
      double y =
          ahead(group->y, group->prevY, playerY, cameraY, steps, &locked);
      if (light && !locked) {
        continue;
      }
      if (!std::isfinite(x) || !std::isfinite(y) ||
          (std::fabs(x) < 0.01 && std::fabs(y) < 0.01)) {
        continue;
      }
      CCPoint offset = {static_cast<float>(x * xScale), static_cast<float>(y)};
      CCArray *objects = group->objects;
      group->findVisible(step);
      for (uint32_t index : group->visible) {
        GameObject *object = Search::at(objects, index);
        if (!Search::onScreen(object)) {
          continue;
        }
        if (!tracked.empty() && isFollowed(object)) {
          continue; // its whole movement is already in shiftTracked()
        }
        CCPoint position = object->getPosition();
        shifted.push_back({object, position});
        // moves the sprites only: the position GD's physics and hitboxes use
        // (m_positionX / m_positionY) is a different one and is not touched
        object->GameObject::setPosition(position + offset);
      }
    }
  }

  // last one first: an object can have been moved more than once
  void restore() {
    for (auto it = shifted.rbegin(); it != shifted.rend(); ++it) {
      it->object->GameObject::setPosition(it->position);
    }
    shifted.clear();
    for (auto it = rotated.rbegin(); it != rotated.rend(); ++it) {
      it->sprite->CCSprite::setRotationX(it->x);
      it->sprite->CCSprite::setRotationY(it->y);
    }
    rotated.clear();
    for (auto it = scaled.rbegin(); it != scaled.rend(); ++it) {
      it->sprite->CCSprite::setScaleX(it->x);
      it->sprite->CCSprite::setScaleY(it->y);
    }
    scaled.clear();
  }
};

// A static camera can follow an object instead of the player, and objects can
// mark the edges the camera stays within. GD reads their position whenever it
// updates the camera. The camera drawn ahead needs them as far ahead as the
// icon, or it stands still while the icon moves on. So their movement is
// noted in every step, and only while the camera is calculated for the draw
// they count as further ahead. No physics runs in between, and the exact
// position is put back right after it.
struct CameraTargets {
  static constexpr int kMost = 6; // followed in x and y, four edges

  struct Target {
    GameObject *object = nullptr;
    double x = 0, y = 0; // position after the last step
    double moveX = 0, moveY = 0;
    double prevX = 0, prevY = 0;
  };
  std::array<Target, kMost> targets{};
  int count = 0;
  uint64_t step = 0;

  void clear() {
    count = 0;
    step = 0;
  }

  // Once per physics step, after GD has moved the objects. Reads only.
  void note(GJBaseGameLayer *layer, uint64_t now) {
    const auto &state = layer->m_gameState;
    const int ids[kMost] = {static_cast<int>(state.m_staticFollowGroup.x),
                            static_cast<int>(state.m_staticFollowGroup.y),
                            state.m_cameraEdgeValue0,
                            state.m_cameraEdgeValue1,
                            state.m_cameraEdgeValue2,
                            state.m_cameraEdgeValue3};
    std::array<Target, kMost> before = targets;
    int known = step + 1 == now ? count : 0;
    step = now;
    count = 0;
    for (int id : ids) {
      GameObject *object = id > 0 ? layer->tryGetMainObject(id) : nullptr;
      if (!object) {
        continue;
      }
      auto same = [object](const Target &t) { return t.object == object; };
      if (std::any_of(targets.begin(), targets.begin() + count, same)) {
        continue;
      }
      Target target;
      target.object = object;
      target.x = object->m_positionX;
      target.y = object->m_positionY;
      auto old = std::find_if(before.begin(), before.begin() + known, same);
      if (old != before.begin() + known) {
        target.moveX = target.x - old->x;
        target.moveY = target.y - old->y;
        target.prevX = old->moveX;
        target.prevY = old->moveY;
      }
      targets[count++] = target;
    }
  }

  // Runs `calculate` with the objects ahead by `steps` physics steps.
  // playerAhead: how far ahead the icon is at that time.
  template <class F>
  void during(const ObjectMotion &motion, CCPoint playerAhead, double steps,
              F &&calculate) {
    std::array<std::pair<double, double>, kMost> real;
    int used = step == motion.step ? count : 0;
    ObjectMotion::Leader playerX = motion.playerX;
    ObjectMotion::Leader playerY = motion.playerY;
    playerX.ahead = playerAhead.x;
    playerY.ahead = playerAhead.y;
    const ObjectMotion::Leader none;
    for (int i = 0; i < used; ++i) {
      Target &t = targets[i];
      real[i] = {t.object->m_positionX, t.object->m_positionY};
      double x = ObjectMotion::ahead(t.moveX, t.prevX, playerX, none, steps);
      double y = ObjectMotion::ahead(t.moveY, t.prevY, playerY, none, steps);
      if (std::isfinite(x) && std::isfinite(y)) {
        t.object->m_positionX = real[i].first + x;
        t.object->m_positionY = real[i].second + y;
      }
    }
    calculate();
    for (int i = 0; i < used; ++i) {
      targets[i].object->m_positionX = real[i].first;
      targets[i].object->m_positionY = real[i].second;
    }
  }
};

// Drawing thousands of moving objects ahead can cost a slow device more
// smoothness than it gives. When the game runs below about 140 fps and that
// work takes a large part of each frame, only the objects that move with the
// player or the camera are still drawn ahead (they would jitter otherwise).
// Tried again after a while, less often each time it was too much.
struct LoadGuard {
  static constexpr double kSlowFrame = 0.007; // seconds
  static constexpr double kShare = 0.12;      // of the time of a frame
  static constexpr double kGain = 0.05;
  static constexpr double kFirstRest = 4.0; // seconds
  static constexpr double kLongestRest = 32.0;
  static constexpr int kMeasure = 30; // frames before a verdict
  static constexpr int kFine = 1200;  // frames without trouble

  bool light = false;
  double lastFrame = 0.0;
  double spent = 0.0; // in this frame
  double frame = 0.0; // averages
  double work = 0.0;
  double until = 0.0;
  double rest = kFirstRest;
  int measured = 0;

  void add(double seconds) {
    if (seconds > 0.0) {
      spent += seconds;
    }
  }

  void endFrame(double now) {
    double length = now - lastFrame;
    double mine = spent;
    lastFrame = now;
    spent = 0.0;
    if (!(length > 0.0) || length > 0.25) {
      return; // the first one, a pause or a long stutter
    }
    if (light) {
      if (now >= until) {
        light = false;
        measured = 0;
      }
      return;
    }
    if (measured == 0) {
      frame = length;
      work = mine;
    } else {
      frame += kGain * (length - frame);
      work += kGain * (mine - work);
    }
    measured = std::min(measured + 1, kFine);
    if (measured >= kMeasure && frame > kSlowFrame && work > kShare * frame) {
      light = true;
      until = now + rest;
      rest = std::min(rest * 2.0, kLongestRest);
    } else if (measured >= kFine) {
      rest = kFirstRest;
    }
  }
};

// Prediction check, object part: how many objects are drawn ahead per frame
// and what that costs.
struct ObjectCheck {
  uint64_t frames = 0, objects = 0, turned = 0, steps = 0;
  size_t most = 0;
  double seconds = 0, longest = 0;
  double stepSeconds = 0, longestStep = 0;
  uint64_t inGroups = 0, onScreen = 0; // summed over those steps
  uint64_t lightFrames = 0;            // see LoadGuard

  // a physics step with running rotate, follow or scale triggers
  void followed(const ObjectMotion &motion, double spent) {
    for (auto *group : motion.tracked) {
      inGroups += group->search.listed.size();
      onScreen += group->tracks.size();
    }
    steps++;
    stepSeconds += spent;
    longestStep = std::max(longestStep, spent);
  }

  void add(size_t count, size_t turnedCount, double spent) {
    if (count == 0 && turnedCount == 0) {
      return;
    }
    frames++;
    turned += turnedCount;
    objects += count;
    most = std::max(most, count);
    seconds += spent;
    longest = std::max(longest, spent);
  }

  void report() {
    if (frames > 0) {
      log::info("Object check: {} frames with moving objects, {} moved on "
                "average (most {}), {:.0f} us per frame (longest {:.0f})",
                frames, objects / frames, most, 1e6 * seconds / frames,
                1e6 * longest);
    }
    if (lightFrames > 0) {
      log::info("Object check: {} frames in light mode", lightFrames);
    }
    if (steps > 0) {
      log::info("Object check: {} steps with rotate / follow triggers, {:.0f} "
                "us per step (longest {:.0f}), {} sprites turned per frame, "
                "{} of {} objects on screen",
                steps, 1e6 * stepSeconds / steps, 1e6 * longestStep,
                frames ? turned / frames : 0, onScreen / steps,
                inGroups / steps);
    }
    *this = ObjectCheck();
  }
};
static ObjectCheck g_objectCheck;

// Prediction check, timing part: does the drawn clock (simulated time plus
// the lead) run evenly against real time from frame to frame? The averages of
// the other checks cannot show that. "Plain" is what the drawn clock would
// have done without the frame pacer. Reads only.
struct TimingCheck {
  struct Clock {
    bool started = false;
    double mean = 0;   // slow average of drawn clock minus real time
    double square = 0; // sum of squared deviations from it
    double worst = 0;

    void add(double offset) {
      if (!started) {
        started = true;
        mean = offset;
      }
      double off = offset - mean;
      mean += 0.01 * off;
      square += off * off;
      worst = std::max(worst, std::fabs(off));
    }
  };

  uint64_t frames = 0, smoothed = 0, slow = 0, stalled = 0;
  double lastReal = 0, total = 0, longest = 0;
  double lastDrawn = 0;
  Clock drawn, plain;

  void add(double real, double simulated, double lead, double plainLead,
           bool regular) {
    double clock = simulated + lead;
    if (lastReal > 0.0) {
      double dt = real - lastReal;
      frames++;
      total += dt;
      longest = std::max(longest, dt);
      if (dt > 1.0 / 300.0) {
        slow++;
      }
      if (clock <= lastDrawn) {
        stalled++;
      }
      if (regular) {
        smoothed++;
      }
      drawn.add(clock - real);
      plain.add(simulated + plainLead - real);
    }
    lastReal = real;
    lastDrawn = clock;
  }

  void report() {
    if (frames > 200) {
      log::info("Timing check: {} frames, {:.2f} ms on average, longest "
                "{:.1f} ms, {} over 3.3 ms, {} stood still, pacer smoothing "
                "{}% | drawn clock off by {:.0f} us (worst {:.0f}), plain "
                "{:.0f} us (worst {:.0f})",
                frames, 1000.0 * total / frames, 1000.0 * longest, slow,
                stalled, 100 * smoothed / frames,
                1e6 * std::sqrt(drawn.square / frames), 1e6 * drawn.worst,
                1e6 * std::sqrt(plain.square / frames), 1e6 * plain.worst);
    }
    *this = TimingCheck();
  }
};
static TimingCheck g_timingCheck;

// Prediction check, cost part: how long the mod's own work and GD's drawing
// take per frame, and what they took in the frames that came out too long.
// Whatever is left of a frame is GD's update, the other mods and the driver.
struct CostCheck {
  struct Cost {
    double snapshot = 0, own = 0, draw = 0; // own includes the snapshot
    double update = 0, visibility = 0;      // update includes visibility
  };
  // GD's update runs before the draw it belongs to: noted here until then
  double update = 0, visibility = 0;
  double total = 0; // all intervals between two draws, without breaks

  // Windows only: the parts of a frame outside the level, since the last draw.
  // Waiting for the graphics card, from there to the next frame (a frame limit
  // sleeps there) and the whole update of the next frame.
  double swap = 0, between = 0, scheduler = 0, swapEnd = 0;
  int stallsLogged = 0;

  void logStall(double interval, const Cost &cost, float x, double played) {
    if (interval < 0.005 || stallsLogged >= 40) {
      return;
    }
    stallsLogged++;
    double known = last.own + last.draw + swap + between + scheduler;
    log::info("Stall check: {:.1f} ms at x={:.0f}, {:.2f} s after the start | "
              "graphics card {:.2f} + between frames {:.2f} + update {:.2f} "
              "(GD's level {:.2f}) + mod {:.2f} + level drawing {:.2f} + other "
              "drawing {:.2f} | timer step {:.2f} ms",
              1e3 * interval, x, played, 1e3 * swap, 1e3 * between,
              1e3 * scheduler, 1e3 * cost.update, 1e3 * last.own,
              1e3 * last.draw, 1e3 * (interval - known), timerStep());
  }

  // How exactly Windows wakes a sleeping program right now, in ms (asks only)
  static double timerStep() {
#ifdef GEODE_IS_WINDOWS
    using Query = long(__stdcall *)(unsigned long *, unsigned long *,
                                    unsigned long *);
    static auto query = reinterpret_cast<Query>(GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "NtQueryTimerResolution"));
    unsigned long coarsest = 0, finest = 0, current = 0;
    if (query && query(&coarsest, &finest, &current) == 0) {
      return current / 10000.0;
    }
#endif
    return 0.0;
  }

  uint64_t frames = 0, slow = 0;
  Cost sum, slowSum, last;
  double lastStart = 0, slowTotal = 0, longestOwn = 0, longestDraw = 0;

  void add(double start, Cost cost, float x, double played) {
    cost.update = update;
    cost.visibility = visibility;
    update = visibility = 0;
    double interval = start - lastStart;
    if (lastStart > 0.0 && interval < 0.25) {
      logStall(interval, cost, x, played);
    }
    swap = between = scheduler = 0;
    if (lastStart > 0.0 && interval < 0.25) {
      total += interval;
    }
    if (lastStart > 0.0 && interval > 1.0 / 300.0 && interval < 0.25) {
      slowSum.update += cost.update;
      slowSum.visibility += cost.visibility;
      slow++;
      slowTotal += interval;
      slowSum.own += last.own;
      slowSum.draw += last.draw;
    }
    frames++;
    sum.snapshot += cost.snapshot;
    sum.own += cost.own;
    sum.draw += cost.draw;
    sum.update += cost.update;
    sum.visibility += cost.visibility;
    longestOwn = std::max(longestOwn, cost.own);
    longestDraw = std::max(longestDraw, cost.draw);
    last = cost;
    lastStart = start;
  }

  void report() {
    if (frames > 200) {
      log::info("Cost check: mod {:.0f} us per frame (state copies {:.0f}, "
                "longest {:.0f}), GD's drawing {:.0f} us (longest {:.0f}) | "
                "{} slow frames of {:.0f} us: mod {:.0f}, drawing {:.0f}",
                1e6 * sum.own / frames, 1e6 * sum.snapshot / frames,
                1e6 * longestOwn, 1e6 * sum.draw / frames, 1e6 * longestDraw,
                slow, slow ? 1e6 * slowTotal / slow : 0.0,
                slow ? 1e6 * slowSum.own / slow : 0.0,
                slow ? 1e6 * slowSum.draw / slow : 0.0);
      // where the whole frame goes; the rest is the graphics card, the
      // screen, a frame limit and everything outside the level
      auto split = [](const char *name, uint64_t count, double all,
                      const Cost &part) {
        if (count == 0) {
          return;
        }
        double us = 1e6 / static_cast<double>(count);
        double rest = all - part.update - part.own - part.draw;
        log::info("Cost check, {} frames ({}): {:.0f} us = GD's update {:.0f} "
                  "(visible objects {:.0f}) + mod {:.0f} + level drawing "
                  "{:.0f} + the rest {:.0f}",
                  name, count, us * all, us * part.update, us * part.visibility,
                  us * part.own, us * part.draw, us * rest);
      };
      split("all", frames, total, sum);
      split("slow", slow, slowTotal, slowSum);
    }
    *this = CostCheck();
  }
};
static CostCheck g_costCheck;

#ifdef GEODE_IS_WINDOWS
// Only for the stall check above: not hooked at all without its file. Both
// just look at the clock around the original function.
class $modify(StallCheckScheduler, CCScheduler) {
  static void onModify(auto &self) {
    for (auto *hook : self.getAllHooks()) {
      hook->setAutoEnable(hasPredictionCheckFile());
      hook->setPriority(Priority::First);
    }
  }

  void update(float dt) override {
    double begin = getCurrentTimestamp();
    if (g_costCheck.swapEnd > 0.0) {
      g_costCheck.between += begin - g_costCheck.swapEnd;
      g_costCheck.swapEnd = 0.0;
    }
    CCScheduler::update(dt);
    g_costCheck.scheduler += getCurrentTimestamp() - begin;
  }
};

class $modify(StallCheckView, CCEGLView) {
  static void onModify(auto &self) {
    for (auto *hook : self.getAllHooks()) {
      hook->setAutoEnable(hasPredictionCheckFile());
      hook->setPriority(Priority::Last);
    }
  }

  void swapBuffers() override {
    double begin = getCurrentTimestamp();
    CCEGLView::swapBuffers();
    double end = getCurrentTimestamp();
    g_costCheck.swap += end - begin;
    g_costCheck.swapEnd = end;
  }
};
#endif

// A motion streak (the icon trail, the ship / UFO / swing fire) is drawn
// from vertices built in its scheduled update, which ends at the player's
// real position. For the draw its newest point is moved by the icon's lead;
// the saved vertices are put back afterwards. Only drawing data changes.
struct StreakHead {
  CCMotionStreak *streak = nullptr;
  unsigned int index = 0;
  ccVertex2F v0{0.f, 0.f};
  ccVertex2F v1{0.f, 0.f};
};

static void shiftStreakHead(CCMotionStreak *streak, const CCPoint &shift,
                            StreakHead &out) {
  out.streak = nullptr;
  // m_bStroke is off once the trail has let go of the player (a cube that
  // landed, a mode change): what is left only fades out where it is.
  if (!streak || !streak->isVisible() || !streak->m_bStroke ||
      streak->m_uNuPoints == 0 ||
      !streak->m_pVertices || streak->m_uNuPoints > streak->m_uMaxPoints) {
    return;
  }
  unsigned int i = streak->m_uNuPoints - 1;
  out.streak = streak;
  out.index = i;
  out.v0 = streak->m_pVertices[i * 2];
  out.v1 = streak->m_pVertices[i * 2 + 1];
  streak->m_pVertices[i * 2].x += shift.x;
  streak->m_pVertices[i * 2].y += shift.y;
  streak->m_pVertices[i * 2 + 1].x += shift.x;
  streak->m_pVertices[i * 2 + 1].y += shift.y;
}

static void restoreStreakHead(StreakHead &head) {
  auto streak = head.streak;
  if (streak && streak->m_pVertices && head.index < streak->m_uMaxPoints) {
    streak->m_pVertices[head.index * 2] = head.v0;
    streak->m_pVertices[head.index * 2 + 1] = head.v1;
  }
  head.streak = nullptr;
}

static size_t gameModeIndex(PlayerObject *p) {
  if (p->m_isShip) return 1;
  if (p->m_isBall) return 2;
  if (p->m_isBird) return 3;
  if (p->m_isDart) return 4;
  if (p->m_isRobot) return 5;
  if (p->m_isSpider) return 6;
  if (p->m_isSwing) return 7;
  return 0;
}

static bool isHoldingJump(PlayerObject *p) {
  constexpr int kJump = static_cast<int>(PlayerButton::Jump);
  return p->m_holdingButtons.count(kJump) && p->m_holdingButtons.at(kJump);
}

static int heldButtons(PlayerObject *p) {
  return (isHoldingJump(p) ? 1 : 0) | (p->m_holdingLeft ? 2 : 0) |
         (p->m_holdingRight ? 4 : 0);
}

// Like checkPrediction, but always on in platformer levels.
static void judgePlatformer(PlayerObject *real, PlayerState &state) {
  auto &choice = state.choice;
  if (real->m_isDead || real->m_isLocked) {
    choice.guesses = {};
    return;
  }
  CCPoint pos = real->getPosition();
  bool drawn = choice.useFull;
  CCPoint full = choice.at(state.realSteps).full;
  CCPoint simple = choice.at(state.realSteps).simple;
  if (choice.judge(pos, state.realSteps, state.inputEpoch,
                   heldButtons(real)) &&
      g_predictionCheck) {
    auto &s = g_checkStats;
    s.choices++;
    s.fullDrawn += drawn ? 1 : 0;
    s.fullSum += PlatformerChoice::distance(pos, full);
    s.simpleSum += PlatformerChoice::distance(pos, simple);
  }
}

// Called at the start of each real physics step: the previous step is
// complete, collisions included.
static void checkPrediction(PlayerObject *real, PlayerState &state) {
  // locked: GD flies the icon into the end of the level, no physics
  if (!g_predictionCheck || real->m_isLocked) {
    return;
  }
  auto &s = g_checkStats;
  s.realSteps++;
  s.platformer = real->m_isPlatformer;
  if (isHoldingJump(real) != s.wasHolding) {
    s.wasHolding = !s.wasHolding;
    s.clicks++;
  }
  uint64_t step = state.realSteps;
  if (step == 0) {
    return;
  }
  auto &slot = state.predicted[step % state.predicted.size()];
  if (slot.step != step) {
    return;
  }
  slot.step = 0;
  // a click the prediction could not know about changed the path
  if (slot.epoch != state.inputEpoch || slot.holding != isHoldingJump(real)) {
    s.skippedInput++;
    double off = std::hypot(real->getPositionX() - slot.pos.x,
                            real->getPositionY() - slot.pos.y);
    if (std::isfinite(off) && off < 30.0) { // not a teleport
      s.corrections++;
      s.correctionSum += off;
      s.correctionMax = std::max(s.correctionMax, off);
    }
    return;
  }
  CCPoint pos = real->getPosition();
  double dx = static_cast<double>(pos.x) - slot.pos.x;
  double dy = static_cast<double>(pos.y) - slot.pos.y;
  double error = std::hypot(dx, dy);
  if (!std::isfinite(error)) {
    return;
  }
  size_t modeIndex = gameModeIndex(real);
  auto &m = s.modes[modeIndex];
  m.samples++;
  m.sumError += error;
  if (error > m.maxError) {
    m.maxError = error;
    m.maxErrorX = pos.x;
  }
  if (error > 0.5) m.overHalf++;
  if (error > 2.0) m.over2++;
  if (error > 0.5 && s.logged < 40) {
    s.logged++;
    log::info("Prediction check: x={:.1f} y={:.1f} error={:.2f} (dx {:.2f}, "
              "dy {:.2f}) {} steps ahead, {:.0f}% of it, mode={} mini={} slope={} "
              "upsideDown={} speed={:.2f} dashing={} sideways={} holding={}",
              pos.x, pos.y, error, dx, dy, slot.ahead, 100.f * slot.drawn,
              PredictionCheckStats::kModes[modeIndex],
              real->m_vehicleSize != 1.0f,
              real->m_isOnSlope || real->m_wasOnSlope, real->m_isUpsideDown,
              real->m_playerSpeed, real->m_isDashing, real->m_isSideways,
              slot.holding);
  }
}

// Largest rotation change per frame still treated as continuous motion (more
// means a mode switch, a snap or a respawn).
static constexpr double kMaxRotationPerFrame = 40.0;
// Largest rotation lead ever drawn.
static constexpr double kMaxRotationLead = 12.0;

// Largest rotation change in one physics step still treated as motion in the
// other modes (the wave flipping direction or a landing snap exceeds it).
static constexpr double kMaxRotationPerStep = 20.0;

// Ship, UFO and swing follow their velocity smoothly: an averaged angular
// velocity is enough. The other modes start, stop and reverse abruptly and use
// the last two physics steps instead (see decayingLead).
static bool hasSmoothRotation(PlayerObject *player) {
  return player->m_isShip || player->m_isBird || player->m_isSwing;
}

static bool isCube(PlayerObject *player) {
  return !player->m_isShip && !player->m_isBird && !player->m_isBall &&
         !player->m_isDart && !player->m_isRobot && !player->m_isSpider &&
         !player->m_isSwing;
}

// Rotation expected `units` seconds after the last step, from the angular
// velocity of the last two steps (degrees per second). A constant spin goes on
// at that speed; one that is slowing down keeps slowing by the same ratio per
// step, so an icon settling on its final angle does not overshoot it; one that
// just started or reversed is not predicted until the next step confirms it.
static double decayingLead(double rateNow, double ratePrev, double stepSeconds,
                           double units) {
  if (!(stepSeconds > 0.0) || !(units > 0.0) || !(rateNow * ratePrev > 0.0))
    return 0.0;
  double ratio = rateNow / ratePrev;
  if (ratio > 0.999)
    return (ratio > 1.0 ? ratePrev : rateNow) * units;
  double steps = units / stepSeconds;
  return rateNow * stepSeconds * ratio * (1.0 - std::pow(ratio, steps)) /
         (1.0 - ratio);
}

// Cube, ball, wave, robot and spider. The angles are read inside GD's update
// only, so a rotation that is not driven by the physics steps measures as zero
// and gets no lead.
static void sampleStepRotation(PlayerObject *player, PlayerState &state) {
  state.angVelValid = false;
  if (state.stepDt <= 0.0f || state.prevStepDt <= 0.0f)
    return;
  double now = wrapDegrees(player->getRotation() - state.stepRot);
  double prev = wrapDegrees(state.stepRot - state.prevStepRot);
  if (!std::isfinite(now) || !std::isfinite(prev) ||
      std::abs(now) > kMaxRotationPerStep ||
      std::abs(prev) > kMaxRotationPerStep)
    return;
  state.angVel = now * 60.0 / state.stepDt;
  state.prevAngVel = prev * 60.0 / state.prevStepDt;
  state.angVelValid =
      std::isfinite(state.angVel) && std::isfinite(state.prevAngVel);
}

static void sampleAngularVelocity(PlayerObject *player, PlayerState &state) {
  if (state.steps <= 0 || state.lastDt <= 0.0f)
    return; // nothing simulated: keep the previous estimate
  if (player->m_isDead || player->m_isDashing) {
    state.angVelValid = false;
    return;
  }
  bool smooth = hasSmoothRotation(player);
  if (smooth != state.smoothRotation) {
    // the two estimates are not interchangeable: start over on a mode switch
    state.smoothRotation = smooth;
    state.angVelValid = false;
  }
  if (!smooth) {
    sampleStepRotation(player, state);
    return;
  }
  double simulated = static_cast<double>(state.lastDt) / 60.0;
  double delta = wrapDegrees(player->getRotation() - state.lastRot);
  if (!std::isfinite(delta) || std::abs(delta) > kMaxRotationPerFrame) {
    state.angVelValid = false;
    return;
  }
  double w = delta / simulated;
  state.angVel = state.angVelValid ? state.angVel + 0.5 * (w - state.angVel) : w;
  state.angVelValid = std::isfinite(state.angVel);
}

// Visual rotation lead for `units` update-delta seconds past the last step.
// `fake` is the already extrapolated copy of `player`; both are only read.
static double rotationLead(PlayerObject *player, PlayerObject *fake,
                           const PlayerState &state, double units) {
  if (!state.angVelValid || !(units > 0.0))
    return 0.0;
  if (player->m_isDead || player->m_isDashing ||
      hasSmoothRotation(player) != state.smoothRotation)
    return 0.0;
  double lead = state.smoothRotation
                    ? state.angVel * units
                    : decayingLead(state.angVel, state.prevAngVel,
                                   state.stepDt / 60.0, units);
  if (!std::isfinite(lead))
    return 0.0;
  // A cube that is (or is predicted to be) on flat ground comes to rest on a
  // quarter turn: never draw it past the next one.
  if (isCube(player) && !player->m_isOnSlope && !fake->m_isOnSlope &&
      (player->m_isOnGround || fake->m_isOnGround)) {
    double rot = player->getRotation();
    double toUpper = std::ceil(rot / 90.0) * 90.0 - rot;
    double toLower = std::floor(rot / 90.0) * 90.0 - rot;
    lead = std::clamp(lead, toLower, toUpper);
  }
  return std::clamp(lead, -kMaxRotationLead, kMaxRotationLead);
}

// The simple way to draw platformer levels ahead (see PlatformerChoice): the
// icon goes on the way it moved in the last physics steps, up to the next
// solid block. This is how far it moved in the last two steps; false when
// that is not known, or when it jumped to another place.
static bool platformerSteps(PlayerObject *player, const PlayerState &state,
                            CCPoint &now, CCPoint &before) {
  if (state.stepStarts < 2 || player->m_isLocked || player->m_isDead) {
    return false;
  }
  now = player->getPosition() - state.stepStart;
  before = state.stepStart - state.prevStepStart;
  constexpr float kJump = 30.f; // further than this in one step: a teleport
  for (float moved : {now.x, now.y, before.x, before.y}) {
    if (!std::isfinite(moved) || std::fabs(moved) >= kJump) {
      return false;
    }
  }
  return true;
}

// The movement on one axis in the ahead-th step from now (1: the next one).
// Under gravity it keeps changing by the same amount, through the top of a
// jump too. Otherwise only a movement that goes on counts: one that starts or
// turns around is not known to until the next step, one that slows down slows
// down further, one that speeds up may already be at its limit.
static float platformerGlide(float now, float before, int ahead, bool falling) {
  constexpr float kGravityStep = 0.2f; // more is a jump, a landing, a pad
  float change = now - before;
  if (falling && std::fabs(change) < kGravityStep) {
    return now + change * static_cast<float>(ahead);
  }
  if (!(now * before > 0.f)) {
    return 0.f;
  }
  if (std::fabs(now) >= std::fabs(before)) {
    return before;
  }
  float next = now + change * static_cast<float>(ahead);
  return next * now > 0.f ? next : 0.f;
}

// The rest of the state GD's movement code carries from one step to the next.
// The list is GD's own: every movement field of PlayerCheckpoint that
// syncFakePlayer does not copy itself, plus the per-level behaviour switches.
// Whatever is not copied would keep the value an older prediction left in the
// fake player and send the next one off the real path.
static void syncFakeMovementState(PlayerObject *fake, PlayerObject *real) {
  fake->m_accelerationOrSpeed = real->m_accelerationOrSpeed;
  fake->m_affectedByForces = real->m_affectedByForces;
  fake->m_ballSpinning = real->m_ballSpinning;
  fake->m_changedDirectionsTime = real->m_changedDirectionsTime;
  fake->m_collidingBetweenSteps = real->m_collidingBetweenSteps;
  fake->m_controlsDisabled = real->m_controlsDisabled;
  fake->m_currentSlope2 = real->m_currentSlope2;
  fake->m_currentSlopeYVelocity = real->m_currentSlopeYVelocity;
  fake->m_decelerationRamp = real->m_decelerationRamp;
  fake->m_decreaseBoostSlide = real->m_decreaseBoostSlide;
  fake->m_diagonalYStep = real->m_diagonalYStep;
  fake->m_fallSpeed = real->m_fallSpeed;
  fake->m_fallStartY = real->m_fallStartY;
  fake->m_fixGravityBug = real->m_fixGravityBug;
  fake->m_forcedSlideLeft = real->m_forcedSlideLeft;
  fake->m_forcedSlideRight = real->m_forcedSlideRight;
  fake->m_forcedSlopeSlide = real->m_forcedSlopeSlide;
  fake->m_gameModeChangedTime = real->m_gameModeChangedTime;
  fake->m_groundYVelocity = real->m_groundYVelocity;
  fake->m_hasPlatformMomentum = real->m_hasPlatformMomentum;
  fake->m_hasStartedFalling = real->m_hasStartedFalling;
  fake->m_isAccelerating = real->m_isAccelerating;
  fake->m_isBallRotating = real->m_isBallRotating;
  fake->m_isCurrentSlopeTop = real->m_isCurrentSlopeTop;
  fake->m_isLocked = real->m_isLocked;
  fake->m_isMoving = real->m_isMoving;
  fake->m_isOnIce = real->m_isOnIce;
  fake->m_isRising = real->m_isRising;
  fake->m_isRotating = real->m_isRotating;
  fake->m_isSliding = real->m_isSliding;
  fake->m_lastFlipTime = real->m_lastFlipTime;
  fake->m_lastGroundXDeltaTime = real->m_lastGroundXDeltaTime;
  fake->m_lastGroundedPos = real->m_lastGroundedPos;
  fake->m_lastLandTime = real->m_lastLandTime;
  fake->m_lastPlayerPos = real->m_lastPlayerPos;
  fake->m_lastRotation = real->m_lastRotation;
  fake->m_lastSlideLeft = real->m_lastSlideLeft;
  fake->m_lastSlopeSnapAtFarEdge = real->m_lastSlopeSnapAtFarEdge;
  fake->m_lastSlopeSnapAtNearEdge = real->m_lastSlopeSnapAtNearEdge;
  fake->m_lastSlopeSnapOffset = real->m_lastSlopeSnapOffset;
  fake->m_lastSlopeSnapY = real->m_lastSlopeSnapY;
  fake->m_lastSpiderFlipTime = real->m_lastSpiderFlipTime;
  fake->m_leftPressedFirst = real->m_leftPressedFirst;
  fake->m_maybeReverseSpeed = real->m_maybeReverseSpeed;
  fake->m_noPotentialSlope = real->m_noPotentialSlope;
  fake->m_objectSnappedTo = real->m_objectSnappedTo;
  fake->m_platformRideTime = real->m_platformRideTime;
  fake->m_platformXMove = real->m_platformXMove;
  fake->m_prevCollisionBottom = real->m_prevCollisionBottom;
  fake->m_prevCollisionTop = real->m_prevCollisionTop;
  fake->m_reverseCooldown = real->m_reverseCooldown;
  fake->m_reverseSync = real->m_reverseSync;
  fake->m_reverseSyncStep = real->m_reverseSyncStep;
  fake->m_ringJumpedSincePress = real->m_ringJumpedSincePress;
  fake->m_rotateSpeed = real->m_rotateSpeed;
  fake->m_rotationSpeed = real->m_rotationSpeed;
  fake->m_scaleXRelated2 = real->m_scaleXRelated2;
  fake->m_scaleXRelated3 = real->m_scaleXRelated3;
  fake->m_scaleXRelated4 = real->m_scaleXRelated4;
  fake->m_scaleXRelated5 = real->m_scaleXRelated5;
  fake->m_slideSlopeAngle = real->m_slideSlopeAngle;
  fake->m_slopeCenterOffset = real->m_slopeCenterOffset;
  fake->m_slopeEndTime = real->m_slopeEndTime;
  fake->m_slopeJumpCount = real->m_slopeJumpCount;
  fake->m_slopeJumpResetTime = real->m_slopeJumpResetTime;
  fake->m_slopeResnapped = real->m_slopeResnapped;
  fake->m_slopeSlidingMaybeRotated = real->m_slopeSlidingMaybeRotated;
  fake->m_slopeSpeedBonus = real->m_slopeSpeedBonus;
  fake->m_slopeStartTime = real->m_slopeStartTime;
  fake->m_slopeVelocity = real->m_slopeVelocity;
  fake->m_snapDistance = real->m_snapDistance;
  fake->m_specialGroundHit = real->m_specialGroundHit;
  fake->m_stateBoostX = real->m_stateBoostX;
  fake->m_stateBoostY = real->m_stateBoostY;
  fake->m_stateJumpBuffered = real->m_stateJumpBuffered;
  fake->m_stateNoWallPush = real->m_stateNoWallPush;
  fake->m_stateOnGround = real->m_stateOnGround;
  fake->m_statePreJump = real->m_statePreJump;
  fake->m_stateScale = real->m_stateScale;
  fake->m_usedRingThisStep = real->m_usedRingThisStep;
  fake->m_wasCollidingTopOrBottom = real->m_wasCollidingTopOrBottom;
  fake->m_wasRobotJump = real->m_wasRobotJump;
  fake->m_wasTeleported = real->m_wasTeleported;
  fake->m_yStart = real->m_yStart;
  fake->m_yVelocityBeforeSlope = real->m_yVelocityBeforeSlope;
  fake->m_yVelocityRelated = real->m_yVelocityRelated;

  // not part of PlayerCheckpoint
  fake->m_stateRingJump = real->m_stateRingJump;
  fake->m_isPlatformer = real->m_isPlatformer;
  fake->m_fixRobotJump = real->m_fixRobotJump;
  fake->m_enable22Changes = real->m_enable22Changes;
  fake->m_enableImpulseFix = real->m_enableImpulseFix;
  fake->m_disablePlayerSqueeze = real->m_disablePlayerSqueeze;
  fake->m_maybeCanRunIntoBlocks = real->m_maybeCanRunIntoBlocks;
  fake->m_hasEverHitRing = real->m_hasEverHitRing;
  fake->m_lastJumpTime = real->m_lastJumpTime;
  fake->m_groundObjectMaterial = real->m_groundObjectMaterial;
  fake->m_isOutOfBounds = real->m_isOutOfBounds;
  fake->m_unkAngle1 = real->m_unkAngle1;
  fake->m_unkA29 = real->m_unkA29;
  fake->m_unkA99 = real->m_unkA99;
}

static void syncFakePlayer(PlayerObject *fake, PlayerObject *real) {
  if (!fake || !real)
    return;
  // the last prediction went through a size portal: back to the real size
  // without the portal effects GD's own function would show
  if (fake->m_vehicleSize != real->m_vehicleSize) {
    phys::togglePlayerScale(fake, real->m_vehicleSize != 1.f);
  }
  fake->copyAttributes(real);
  syncFakeMovementState(fake, real);

  fake->setPosition(real->getPosition());
  fake->setRotation(real->getRotation());
  fake->m_position = real->m_position;
  fake->m_positionX = real->m_positionX;
  fake->m_positionY = real->m_positionY;
  fake->m_unmodifiedPositionX = real->m_unmodifiedPositionX;
  fake->m_unmodifiedPositionY = real->m_unmodifiedPositionY;
  fake->m_lastPosition = real->m_lastPosition;
  fake->m_lastPortalPos = real->m_lastPortalPos;

  fake->m_yVelocity = real->m_yVelocity;
  fake->m_platformerXVelocity = real->m_platformerXVelocity;
  fake->m_platformMomentum = real->m_platformMomentum;
  fake->m_ballRollSpeed = real->m_ballRollSpeed;
  fake->m_gravity = real->m_gravity;
  fake->m_gravityMod = real->m_gravityMod;
  fake->m_speedMultiplier = real->m_speedMultiplier;
  fake->m_playerSpeed = real->m_playerSpeed;
  fake->m_vehicleSize = real->m_vehicleSize;
  fake->m_isUpsideDown = real->m_isUpsideDown;
  fake->setFlipY(real->isFlipY());
  fake->setFlipX(real->isFlipX());

  fake->m_isOnGround = real->m_isOnGround;
  fake->m_touchingGround = real->m_touchingGround;
  fake->m_landedSinceFlip = real->m_landedSinceFlip;
  fake->m_wasTouchingGround = real->m_wasTouchingGround;
  fake->m_isOnSlope = real->m_isOnSlope;
  fake->m_wasOnSlope = real->m_wasOnSlope;
  fake->m_slopeRotation = real->m_slopeRotation;
  fake->m_slopeAngle = real->m_slopeAngle;
  fake->m_slopeAngleRadians = real->m_slopeAngleRadians;
  fake->m_currentSlope = real->m_currentSlope;
  fake->m_currentPotentialSlope = real->m_currentPotentialSlope;
  fake->m_lastGroundObject = real->m_lastGroundObject;
  fake->m_preLastGroundObject = real->m_preLastGroundObject;
  fake->m_maybeLastGroundObject = real->m_maybeLastGroundObject;
  fake->m_collidingWithSlopeId = real->m_collidingWithSlopeId;
  fake->m_slopeIsDownhill = real->m_slopeIsDownhill;
  fake->m_potentialSlopeMap = real->m_potentialSlopeMap;

  fake->m_collidedObject = real->m_collidedObject;
  fake->m_collidingWithLeft = real->m_collidingWithLeft;
  fake->m_collidingWithRight = real->m_collidingWithRight;
  fake->m_isCollidingWithSlope = real->m_isCollidingWithSlope;
  fake->m_maybeIsColliding = real->m_maybeIsColliding;
  fake->m_brokeBlockSincePress = real->m_brokeBlockSincePress;
  fake->m_touchedPad = real->m_touchedPad;
  fake->m_isGoingLeft = real->m_isGoingLeft;
  fake->m_isSideways = real->m_isSideways;

  fake->m_lastCollisionBottom = real->m_lastCollisionBottom;
  fake->m_lastCollisionTop = real->m_lastCollisionTop;
  fake->m_lastCollisionLeft = real->m_lastCollisionLeft;
  fake->m_lastCollisionRight = real->m_lastCollisionRight;
  fake->m_collidedTopMinY = real->m_collidedTopMinY;
  fake->m_collidedBottomMaxY = real->m_collidedBottomMaxY;
  fake->m_collidedLeftMaxX = real->m_collidedLeftMaxX;
  fake->m_collidedRightMinX = real->m_collidedRightMinX;

  fake->m_touchedRings = real->m_touchedRings;
  if (fake->m_touchingRings && real->m_touchingRings) {
    fake->m_touchingRings->removeAllObjects();
    for (unsigned int i = 0; i < real->m_touchingRings->count(); i++) {
      fake->m_touchingRings->addObject(real->m_touchingRings->objectAtIndex(i));
    }
  }
  fake->m_touchedRing = real->m_touchedRing;
  fake->m_touchedCustomRing = real->m_touchedCustomRing;
  fake->m_touchedGravityPortal = real->m_touchedGravityPortal;
  fake->m_usedRings = real->m_usedRings;
  fake->m_lastActivatedPortal = real->m_lastActivatedPortal;

  if (fake->m_collisionLogTop)
    fake->m_collisionLogTop->removeAllObjects();
  if (fake->m_collisionLogBottom)
    fake->m_collisionLogBottom->removeAllObjects();
  if (fake->m_collisionLogLeft)
    fake->m_collisionLogLeft->removeAllObjects();
  if (fake->m_collisionLogRight)
    fake->m_collisionLogRight->removeAllObjects();

  fake->m_holdingLeft = real->m_holdingLeft;
  fake->m_holdingRight = real->m_holdingRight;
  fake->m_holdingButtons = real->m_holdingButtons;
  fake->m_jumpBuffered = real->m_jumpBuffered;
  fake->m_wasJumpBuffered = real->m_wasJumpBuffered;
  fake->m_hasEverJumped = real->m_hasEverJumped;
  fake->m_isDashing = real->m_isDashing;
  fake->m_isDead = real->m_isDead;
  fake->m_inputsLocked = real->m_inputsLocked;
  fake->m_totalTime = real->m_totalTime;

  fake->m_isShip = real->m_isShip;
  fake->m_isBird = real->m_isBird;
  fake->m_isBall = real->m_isBall;
  fake->m_isDart = real->m_isDart;
  fake->m_isRobot = real->m_isRobot;
  fake->m_isSpider = real->m_isSpider;
  fake->m_isSwing = real->m_isSwing;
  fake->m_playEffects = false;

  fake->m_stateHitHead = real->m_stateHitHead;
  fake->m_stateDartSlide = real->m_stateDartSlide;
  fake->m_stateNoAutoJump = real->m_stateNoAutoJump;
  fake->m_stateFlipGravity = real->m_stateFlipGravity;
  fake->m_stateForce = real->m_stateForce;
  fake->m_stateForceVector = real->m_stateForceVector;
  fake->m_touchedForceIds = real->m_touchedForceIds;

  fake->m_dashX = real->m_dashX;
  fake->m_dashY = real->m_dashY;
  fake->m_dashAngle = real->m_dashAngle;
  fake->m_dashStartTime = real->m_dashStartTime;
  fake->m_dashRing = real->m_dashRing;

  if (fake->m_waveTrail && fake->m_waveTrail->m_pointArray) {
    fake->m_waveTrail->m_pointArray->removeAllObjects();
  }
  if (fake->m_regularTrail) {
    fake->m_regularTrail->stopStroke();
  }
  if (fake->m_shipStreak) {
    fake->m_shipStreak->stopStroke();
  }
}

static bool isFakePlayer(PlayerObject *player);

static void cleanUpFakePlayer(PlayerObject *&player) {
  if (!player)
    return;

  if (Bot::get()->trajectory().m_fakePlayer1 == player) {
    Bot::get()->trajectory().m_fakePlayer1 = nullptr;
  }
  if (Bot::get()->trajectory().unsafeInner()->m_fakePlayer1 == player) {
    Bot::get()->trajectory().unsafeInner()->m_fakePlayer1 = nullptr;
  }
  if (Bot::get()->trajectory().m_fakePlayer2 == player) {
    Bot::get()->trajectory().m_fakePlayer2 = nullptr;
  }
  if (Bot::get()->trajectory().unsafeInner()->m_fakePlayer2 == player) {
    Bot::get()->trajectory().unsafeInner()->m_fakePlayer2 = nullptr;
  }

  player->release();
  player = nullptr;
}

class $modify(MyBGL, GJBaseGameLayer) {
  struct CameraState {
    float cameraFlip;
    float cameraWidthOffset;
    float cameraHeightOffset;
    float cameraUnzoomedHeightOffset;
    float targetCameraHeightOffset;
    bool calculateTargetHeightOffset;
    bool staticCameraShake;
    bool skipCameraShake;
    float cameraWidth;
    float cameraHeight;
    float cameraUnzoomedX;
    float halfCameraWidth;
    float unk31f8;
    bool unk322a;
    cocos2d::CCPoint cameraPosition;
    cocos2d::CCPoint cameraOffset;
    float cameraZoom;
    float cameraAngle;
  };

  CameraState saveCameraState() {
    CameraState state;
    state.cameraFlip = m_cameraFlip;
    state.cameraWidthOffset = m_cameraWidthOffset;
    state.cameraHeightOffset = m_cameraHeightOffset;
    state.cameraUnzoomedHeightOffset = m_cameraUnzoomedHeightOffset;
    state.targetCameraHeightOffset = m_targetCameraHeightOffset;
    state.calculateTargetHeightOffset = m_calculateTargetHeightOffset;
    state.staticCameraShake = m_staticCameraShake;
    state.skipCameraShake = m_skipCameraShake;
    state.cameraWidth = m_cameraWidth;
    state.cameraHeight = m_cameraHeight;
    state.cameraUnzoomedX = m_cameraUnzoomedX;
    state.halfCameraWidth = m_halfCameraWidth;
    state.unk31f8 = m_unk31f8;
    state.unk322a = m_unk322a;
    state.cameraPosition = m_gameState.m_cameraPosition;
    state.cameraOffset = m_gameState.m_cameraOffset;
    state.cameraZoom = m_gameState.m_cameraZoom;
    state.cameraAngle = m_gameState.m_cameraAngle;
    return state;
  }

  void restoreCameraState(const CameraState &state) {
    m_cameraFlip = state.cameraFlip;
    m_cameraWidthOffset = state.cameraWidthOffset;
    m_cameraHeightOffset = state.cameraHeightOffset;
    m_cameraUnzoomedHeightOffset = state.cameraUnzoomedHeightOffset;
    m_targetCameraHeightOffset = state.targetCameraHeightOffset;
    m_calculateTargetHeightOffset = state.calculateTargetHeightOffset;
    m_staticCameraShake = state.staticCameraShake;
    m_skipCameraShake = state.skipCameraShake;
    m_cameraWidth = state.cameraWidth;
    m_cameraHeight = state.cameraHeight;
    m_cameraUnzoomedX = state.cameraUnzoomedX;
    m_halfCameraWidth = state.halfCameraWidth;
    m_unk31f8 = state.unk31f8;
    m_unk322a = state.unk322a;
    m_gameState.m_cameraPosition = state.cameraPosition;
    m_gameState.m_cameraOffset = state.cameraOffset;
    m_gameState.m_cameraZoom = state.cameraZoom;
    m_gameState.m_cameraAngle = state.cameraAngle;
  }

  // the tween that turns the level over after a mirror portal
  static constexpr int kMirrorTween = 7;

  static bool isMirrorTurning(float progress) {
    return progress > 0.f && progress < 1.f;
  }

  ObjectMotion::MirrorView mirrorView() {
    ObjectMotion::MirrorView view;
    float progress = m_gameState.m_levelFlipProgress;
    float zoom = m_gameState.m_cameraZoom;
    if (isMirrorTurning(progress) && zoom > 0.f) {
      view.turn = m_cameraFlip == -1.f ? 1.0 - progress : progress;
      view.center =
          m_gameState.m_cameraPosition.x +
          0.5 * CCDirector::sharedDirector()->getWinSize().width / zoom;
    }
    return view;
  }

  struct GroundState {
    float x;
    float y;
    float scaleX;
    float scaleY;
    float rotation;
    float offset;
    float unk;
    bool showGround;
    bool showGround1;
    bool showGround2;
    bool cameraRotated;
  };

  GroundState saveGroundState(GJGroundLayer *ground) {
    GroundState state = {0};
    if (ground) {
      state.x = ground->getPositionX();
      state.y = ground->getPositionY();
      state.scaleX = ground->getScaleX();
      state.scaleY = ground->getScaleY();
      state.rotation = ground->getRotation();
      state.offset = ground->m_ground1Offset;
      state.unk = ground->m_unk1cc;
      state.showGround = ground->m_showGround;
      state.showGround1 = ground->m_showGround1;
      state.showGround2 = ground->m_showGround2;
      state.cameraRotated = ground->m_cameraRotated;
    }
    return state;
  }

  void restoreGroundState(GJGroundLayer *ground, const GroundState &state) {
    if (ground) {
      restoreNode(ground, {state.x, state.y}, state.rotation, state.scaleX,
                  state.scaleY);
      ground->m_ground1Offset = state.offset;
      ground->m_unk1cc = state.unk;
      ground->m_showGround = state.showGround;
      ground->m_showGround1 = state.showGround1;
      ground->m_showGround2 = state.showGround2;
      ground->m_cameraRotated = state.cameraRotated;
    }
  }

  struct SavedNodeState {
    cocos2d::CCNode *node;
    cocos2d::CCPoint position;
    float rotation;
    float scaleX;
    float scaleY;
    bool visible;
    unsigned char opacity;
    // the node's colour interface, found once when it is saved (null if it
    // has none); valid as long as the node, which is retained
    cocos2d::CCRGBAProtocol *rgba;
  };

  // Each saved node is retained until releaseSavedNodes(), so its pointer
  // stays valid for the whole draw even if GD removes it meanwhile.
  void saveNodePositionsRecursive(cocos2d::CCNode *node,
                                  std::vector<SavedNodeState> &saved) {
    if (!node)
      return;
    node->retain();
    unsigned char opacity = 255;
    auto rgba = dynamic_cast<cocos2d::CCRGBAProtocol *>(node);
    if (rgba) {
      opacity = rgba->getOpacity();
    }
    saved.push_back({node, node->getPosition(), node->getRotation(),
                     node->getScaleX(), node->getScaleY(), node->isVisible(),
                     opacity, rgba});
    if (node->getChildren()) {
      for (auto *child :
           geode::cocos::CCArrayExt<cocos2d::CCNode *>(node->getChildren())) {
        saveNodePositionsRecursive(child, saved);
      }
    }
  }

  static void releaseSavedNodes(std::vector<SavedNodeState> &saved) {
    for (const auto &state : saved) {
      state.node->release();
    }
    saved.clear();
  }

  // Whether the node is still in root's tree (root included). Walking up the
  // parents costs a few steps per node; the old way rebuilt a hash set of the
  // whole tree on every restore.
  static bool isInTree(cocos2d::CCNode *node, cocos2d::CCNode *root) {
    for (auto *n = node; n; n = n->getParent()) {
      if (n == root)
        return true;
    }
    return false;
  }

  void restoreNodePositions(const std::vector<SavedNodeState> &saved,
                            cocos2d::CCNode *root) {
    if (!root)
      return;

    for (const auto &state : saved) {
      if (isInTree(state.node, root)) {
        restoreNode(state.node, state.position, state.rotation, state.scaleX,
                    state.scaleY);
        if (state.node->isVisible() != state.visible) {
          state.node->setVisible(state.visible);
        }
        if (state.rgba && state.rgba->getOpacity() != state.opacity) {
          state.rgba->setOpacity(state.opacity);
        }
      }
    }
  }

  // Puts a node's transform back, calling only the setters whose value
  // actually changed. Every cocos setter marks the node (and, for a batched
  // sprite, its whole subtree) for recalculation, so restoring the nodes the
  // camera did not move costs nothing this way. The end state is exactly the
  // same as calling every setter.
  static void restoreNode(cocos2d::CCNode *node, const cocos2d::CCPoint &pos,
                          float rotation, float scaleX, float scaleY) {
    const auto &now = node->getPosition();
    if (now.x != pos.x || now.y != pos.y) {
      node->setPosition(pos);
    }
    // setRotation sets both axes, so both are compared
    if (node->getRotationX() != rotation || node->getRotationY() != rotation) {
      node->setRotation(rotation);
    }
    if (node->getScaleX() != scaleX) {
      node->setScaleX(scaleX);
    }
    if (node->getScaleY() != scaleY) {
      node->setScaleY(scaleY);
    }
  }

  struct Fields {
    PlayerState p1;
    PlayerState p2;
    PlayerObject *m_fakePlayer1 = nullptr;
    PlayerObject *m_fakePlayer2 = nullptr;
    bool m_enableSolidCollisions = true;
    double m_teleportYOffset = 0.0;
    // What happens on the predicted path of P1 / P2 that also changes the
    // other player in dual mode, and when (on P1's physics clock): a speed
    // portal, and a flip while the gravity of the two is linked.
    struct DualAhead {
      float speed = 0.f;
      double speedTime = 0.0;
      bool flips = false;
      bool upsideDown = false; // the other player, after the flip
      double flipTime = 0.0;
    };
    std::array<DualAhead, 2> m_dualAhead{};
    double m_frameDt = 0.0;
    FramePacer m_pacer;
    ObjectMotion m_objectMotion;
    CameraTargets m_cameraTargets;
    LoadGuard m_loadGuard;
    std::vector<GameObject *> m_nearSlopes; // platformer, see stopAtSlope()

    // Buffers the draw reuses every frame, so their memory is allocated once
    // per level instead of once per frame.
    std::vector<GameObject *> m_savedSolidObjects;
    std::vector<GameObject *> m_savedHazardObjects;
    std::vector<SavedNodeState> m_savedGround1;
    std::vector<SavedNodeState> m_savedGround2;
    std::vector<SavedNodeState> m_savedMiddleground;
    GameStateSnapshot m_gameStateSnapshot;

    // Set when GD kills the fake player during a prediction (it hit a
    // hazard). Only the drawn prediction reads it.
    bool m_fakeHitHazard = false;

    ~Fields() {
      if (g_predictionCheck) {
        g_leadCheck.reset();
      }
      g_checkStats.report("level closed");
      g_cameraCheck.report();
      g_objectCheck.report();
      g_timingCheck.report();
      g_costCheck.report();
      cleanUpFakePlayer(m_fakePlayer1);
      cleanUpFakePlayer(m_fakePlayer2);
    }
  };

  static void onModify(auto &self) {
    (void)self.setHookPriority("GJBaseGameLayer::update", Priority::VeryEarly);
    (void)self.setHookPriority("GJBaseGameLayer::visit", Priority::VeryLate);
    (void)self.setHookPriority("GJBaseGameLayer::flipGravity",
                               Priority::VeryEarly);
    (void)self.setHookPriority("GJBaseGameLayer::collisionCheckObjects",
                               Priority::VeryEarly);
    (void)self.setHookPriority("GJBaseGameLayer::teleportPlayer",
                               Priority::VeryEarly);
    (void)self.setHookPriority("GJBaseGameLayer::toggleFlipped",
                               Priority::VeryEarly);
  }

  void flipGravity(PlayerObject *player, bool gravity, bool unk) {
    if (g_softToggle) {
      GJBaseGameLayer::flipGravity(player, gravity, unk);
      return;
    }
    if (isFakePlayer(player)) {
      phys::flipGravity(player, gravity);
    } else {
      GJBaseGameLayer::flipGravity(player, gravity, unk);
    }
  }

  void teleportPlayer(TeleportPortalObject *obj, PlayerObject *player) {
    if (g_softToggle) {
      GJBaseGameLayer::teleportPlayer(obj, player);
      return;
    }
    if (isFakePlayer(player)) {
      phys::teleportPlayer(this, obj, player);
    } else {
      GJBaseGameLayer::teleportPlayer(obj, player);
    }
  }

  void collisionCheckObjects(PlayerObject *player,
                             std::vector<GameObject *> *objects, int length,
                             float dt) {
    if (g_softToggle) {
      GJBaseGameLayer::collisionCheckObjects(player, objects, length, dt);
      return;
    }
    if (isFakePlayer(player)) {
      phys::collisionCheckObjects(this, player, objects, length, dt,
                                  m_fields->m_enableSolidCollisions);
    } else {
      GJBaseGameLayer::collisionCheckObjects(player, objects, length, dt);
      if (player && !g_extrapolating && player->m_isPlatformer) {
        noteSlopes(player, objects, length);
      }
    }
  }

  void toggleFlipped(bool flip, bool noEffects) {
    if (g_softToggle) {
      GJBaseGameLayer::toggleFlipped(flip, noEffects);
      return;
    }
    if (g_extrapolating) {
      return;
    }
    GJBaseGameLayer::toggleFlipped(flip, noEffects);
  }

  // Defence in depth. The visual pass runs GD's own PlayerObject::update,
  // checkCollisions and updateCamera on the fake players / camera; none of
  // them should reach these, but if a GD code path ever does, the visual pass
  // must not collect, destroy, spawn, toggle, count or fire anything in the
  // real level. g_extrapolating is only ever set inside visit().
  void gameEventTriggered(GJGameEvent event, int material, int playerID) {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    GJBaseGameLayer::gameEventTriggered(event, material, playerID);
  }

  void spawnGroup(int group, bool ordered, double delay,
                  std::vector<int> const &remapKeys, int triggerID,
                  int controlID) {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    GJBaseGameLayer::spawnGroup(group, ordered, delay, remapKeys, triggerID,
                                controlID);
  }

  void toggleGroupTriggered(int group, bool activate,
                            std::vector<int> const &remapKeys, int triggerID,
                            int controlID) {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    GJBaseGameLayer::toggleGroupTriggered(group, activate, remapKeys,
                                          triggerID, controlID);
  }

  void destroyObject(GameObject *object) {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    GJBaseGameLayer::destroyObject(object);
  }

  void pickupItem(EffectGameObject *object) {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    GJBaseGameLayer::pickupItem(object);
  }

  void activateItemEditTrigger(ItemTriggerGameObject *object) {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    GJBaseGameLayer::activateItemEditTrigger(object);
  }

  // One physics step, in update-delta seconds (GD runs 240 steps per second,
  // fewer when time warp is below 1).
  double stepQuantum() {
    double timeWarp =
        std::isfinite(m_gameState.m_timeWarp) ? m_gameState.m_timeWarp : 1.0;
    if (timeWarp <= 0.0) {
      timeWarp = 1.0;
    }
    return std::min(timeWarp, 1.0) / kPhysicsTps;
  }

  // A queued click's time on the mod's clock (getCurrentTimestamp), on every
  // platform and with or without Click Between Frames. A click still in the
  // queue was made after the last update began, so a timestamp far from that
  // is on another clock: it is mapped through GD's platform clock, and if
  // even that does not fit, the click is taken as made just now. That way a
  // click is never left out of the prediction because of its clock.
  double clickTimeOnOurClock(double t, double lastTime, double targetTime,
                             double offset) {
    constexpr double kSlackBack = 0.25; // seconds
    constexpr double kSlackAhead = 0.05;
    auto plausible = [&](double v) {
      return std::isfinite(v) && v >= lastTime - kSlackBack &&
             v <= targetTime + kSlackAhead;
    };
    if (plausible(t)) {
      return t;
    }
    double mapped = t + offset;
    if (plausible(mapped)) {
      return mapped;
    }
    return std::clamp(static_cast<double>(getCurrentTimestamp()), lastTime,
                      std::max(lastTime, targetTime));
  }

  // Without Click Between Frames GD itself decides where a queued click takes
  // effect: with Click Between Steps on, in the physics step its timestamp
  // falls in, otherwise at the start of the next update. The drawn prediction
  // applies it at the same place, so the icon reacts in the first frame drawn
  // after the click and nothing has to be corrected when physics catches up.
  // GD's queue is only read.
  template <class Filter>
  void collectQueuedClicks(std::vector<PlayerButtonCommand> &out,
                           double lastTime, double targetTime,
                           double timeScale, Filter &&isTarget) {
    double step = stepQuantum() / timeScale; // one physics step, in seconds
    bool perStep = m_clickBetweenSteps && std::isfinite(step) && step > 0.0;
    double offset = inputClockOffset();

    for (auto cmd : m_queuedButtons) {
      if (!isTarget(cmd)) {
        continue;
      }
      double t =
          clickTimeOnOurClock(cmd.m_timestamp, lastTime, targetTime, offset);
      if (perStep) {
        double index = std::floor(std::max(0.0, t - lastTime) / step);
        t = lastTime + (index + 0.5) * step;
      } else {
        t = lastTime;
      }
      cmd.m_timestamp = t;
      out.push_back(cmd);
    }
  }

  bool inPlatformer() {
    return (m_player1 && m_player1->m_isPlatformer) ||
           (m_player2 && m_player2->m_isPlatformer);
  }

  // The same for a slope: the icon is lifted (or pushed down, below a ceiling)
  // onto it instead of going on into it.
  CCPoint stopAtSlope(PlayerObject *player, GameObject *slope, CCPoint at,
                      CCPoint shift, float half, double steps) {
    if (slope->m_isGroupDisabled || slope->m_isDisabled ||
        slope->m_isNoTouch) {
      return shift;
    }
    // GD's directions of a slope whose surface is at the bottom
    int direction = slope->m_slopeDirection;
    bool ceiling = direction == 1 || direction == 3 || direction == 5 ||
                   direction == 6;
    if (slope->m_isPassable && ceiling != player->m_isUpsideDown) {
      return shift; // one-way: only stops a fall
    }
    CCRect rect = slope->getObjectRect();
    float width = rect.getMaxX() - rect.getMinX();
    float height = rect.getMaxY() - rect.getMinY();
    CCPoint slopeStep;
    if (!(width > 1.f) || !(height > 1.f) ||
        !m_fields->m_objectMotion.stepOf(this, slope, slopeStep)) {
      return shift;
    }
    float rise = height / width;
    float base = rect.getMinY();
    if (!slope->m_slopeUphill) {
      rise = -rise;
      base = rect.getMaxY();
    }
    float side = ceiling ? -1.f : 1.f;
    float stretch = std::sqrt(1.f + rise * rise);
    // from the surface to the middle of the icon
    auto distance = [&](CCPoint point) {
      float surface = base + (point.x - rect.getMinX()) * rise;
      return side * (point.y - surface) / stretch;
    };
    CCPoint target =
        at + shift - slopeStep * static_cast<float>(steps); // seen from it
    float touches = target.x + side * rise / stretch * half;
    if (touches < rect.getMinX() || touches > rect.getMaxX()) {
      return shift;
    }
    float now = distance(at);
    if (now < half - 4.f) {
      return shift; // inside it or on its other side
    }
    // an icon already on it keeps the distance GD gave it
    float missing = std::min(now, half) - distance(target);
    if (missing > 0.f && missing < 15.f) {
      shift.y += side * missing * stretch;
    }
    return shift;
  }

  // Notes the slopes around the player for stopAtSlope(). GD's own list of
  // nearby blocks has only the solid ones.
  void noteSlopes(PlayerObject *player, std::vector<GameObject *> *objects,
                  int length) {
    if (!objects) {
      return;
    }
    constexpr size_t kMost = 64;
    auto &slopes = m_fields->m_nearSlopes;
    CCPoint at = player->getPosition();
    size_t count = std::min(objects->size(),
                            static_cast<size_t>(std::max(length, 0)));
    for (size_t i = 0; i < count && slopes.size() < kMost; ++i) {
      GameObject *object = (*objects)[i];
      if (!object || object->m_objectType != GameObjectType::Slope ||
          object->m_slopeIsHazard) {
        continue;
      }
      CCRect rect = object->getObjectRect();
      constexpr float kReach = 60.f;
      if (rect.getMinX() < at.x + kReach && rect.getMaxX() > at.x - kReach &&
          rect.getMinY() < at.y + kReach && rect.getMaxY() > at.y - kReach) {
        slopes.push_back(object);
      }
    }
  }

  // Platformer levels: how much of `shift` the icon can go before it would be
  // inside a solid block, `steps` physics steps from now. Looks only at the
  // blocks GD itself found around the player in its last step, and changes
  // nothing.
  CCPoint stopAtSolids(PlayerObject *player, CCPoint shift, double steps) {
    constexpr float kSlack = 1.f; // a block the icon stands on is no wall
    float half = (player->m_isDart ? 5.f : 15.f) * player->m_vehicleSize;
    CCPoint at = player->getPosition();
    float left = at.x - half, right = at.x + half;
    float bottom = at.y - half, top = at.y + half;
    float reach = std::fabs(shift.x) + std::fabs(shift.y) + 30.f;
    size_t count = std::min<size_t>(std::max(m_solidCollisionObjectsCount, 0),
                                    m_solidCollisionObjects.size());
    for (size_t i = 0; i < count; ++i) {
      GameObject *object = m_solidCollisionObjects[i];
      if (!object ||
          (object->m_objectType != GameObjectType::Solid &&
           object->m_objectType != GameObjectType::Breakable) ||
          object->m_isGroupDisabled || object->m_isDisabled ||
          object->m_isNoTouch || object->m_objectRadius > 0.f) {
        continue;
      }
      // (GD uses this upright box for a turned block as well)
      CCRect rect = object->getObjectRect();
      if (rect.getMinX() > right + reach || rect.getMaxX() < left - reach ||
          rect.getMinY() > top + reach || rect.getMaxY() < bottom - reach) {
        continue;
      }
      CCPoint blockStep;
      if (!m_fields->m_objectMotion.stepOf(this, object, blockStep)) {
        continue;
      }
      // the icon as seen from the block
      CCPoint block = blockStep * static_cast<float>(steps);
      CCPoint seen = shift - block;
      bool above = right - kSlack > rect.getMinX() &&
                   left + kSlack < rect.getMaxX();
      bool beside = top - kSlack > rect.getMinY() &&
                    bottom + kSlack < rect.getMaxY();
      // one-way blocks only stop a fall
      bool stopsDown = !object->m_isPassable || !player->m_isUpsideDown;
      bool stopsUp = !object->m_isPassable || player->m_isUpsideDown;
      if (above && stopsDown && bottom + kSlack >= rect.getMaxY()) {
        seen.y = std::max(seen.y, std::min(0.f, rect.getMaxY() - bottom));
      } else if (above && stopsUp && top - kSlack <= rect.getMinY()) {
        seen.y = std::min(seen.y, std::max(0.f, rect.getMinY() - top));
      } else if (beside && !object->m_isPassable &&
                 !(player->m_isOnSlope &&
                   (player->m_isUpsideDown ? top - rect.getMinY()
                                           : rect.getMaxY() - bottom) <
                       10.f * player->m_vehicleSize)) {
        // (from a slope the icon goes up onto the block at its end)
        if (left + kSlack >= rect.getMaxX()) {
          seen.x = std::max(seen.x, std::min(0.f, rect.getMaxX() - left));
        } else if (right - kSlack <= rect.getMinX()) {
          seen.x = std::min(seen.x, std::max(0.f, rect.getMinX() - right));
        }
      }
      shift = seen + block;
    }
    for (GameObject *slope : m_fields->m_nearSlopes) {
      shift = stopAtSlope(player, slope, at, shift, half, steps);
    }
    constexpr float kGround = 90.f;
    if (bottom + kSlack >= kGround) {
      shift.y = std::max(shift.y, std::min(0.f, kGround - bottom));
    }
    return shift;
  }

  // Both only take notes for the draw (see ObjectMotion): GD's own function
  // runs with exactly the arguments it was called with.
  void processMoveActionsStep(float dt, bool visibleFrame) {
    if (!g_softToggle && m_player1) {
      m_fields->m_objectMotion.beginStep(m_player1->getPosition(),
                                         m_gameState.m_cameraPosition);
      m_fields->m_nearSlopes.clear();
      if (inPlatformer()) {
        auto noteStart = [](PlayerObject *player, PlayerState &state) {
          if (player) {
            state.prevStepStart = state.stepStart;
            state.stepStart = player->getPosition();
            state.stepStarts = std::min(state.stepStarts + 1, 2);
          }
        };
        noteStart(m_player1, m_fields->p1);
        noteStart(m_player2, m_fields->p2);
      }
    }
    GJBaseGameLayer::processMoveActionsStep(dt, visibleFrame);
    if (!g_softToggle && m_player1) {
      m_fields->m_cameraTargets.note(this, m_fields->m_objectMotion.step);
    }
    if (!g_softToggle && m_player1 && m_effectManager &&
        !m_fields->m_loadGuard.light) {
      double begin = getCurrentTimestamp();
      auto &motion = m_fields->m_objectMotion;
      for (auto *command : m_effectManager->m_rotationActionVector) {
        if (command) {
          motion.follow(phys::getGroup(this, command->m_targetGroupID));
        }
      }
      for (auto *command : m_effectManager->m_transformActionVector) {
        if (command) {
          motion.follow(phys::getGroup(this, command->m_targetGroupID));
        }
      }
      for (auto *node : m_effectManager->m_followActionVector) {
        if (node) {
          motion.follow(phys::getGroup(this, node->getTag()));
        }
      }
      for (auto *node : m_effectManager->m_followPlayerActionVector) {
        if (node) {
          motion.follow(phys::getGroup(this, node->getTag()));
        }
      }
      if (!motion.tracked.empty()) {
        double spent = getCurrentTimestamp() - begin;
        m_fields->m_loadGuard.add(spent);
        if (g_predictionCheck) {
          g_objectCheck.followed(motion, spent);
        }
      }
    }
  }

  void moveObjects(CCArray *objects, double dx, double dy, bool lockPlayerY) {
    if (!g_softToggle) {
      m_fields->m_objectMotion.record(objects, dx, dy);
    }
    GJBaseGameLayer::moveObjects(objects, dx, dy, lockPlayerY);
  }

  void update(float dt) override {
    m_fields->m_frameDt = dt;
    auto playLayer = geode::cast::typeinfo_cast<PlayLayer *>(this);
    if (g_softToggle || !playLayer) {
      m_fields->m_pacer.invalidate();
      GJBaseGameLayer::update(dt);
      return;
    }

    // GD zeroes the delta while the resume timer runs: nothing is simulated
    // and nothing should be presented either
    bool resuming = m_resumeTimer > 0;

    m_fields->p1.steps = 0;
    m_fields->p2.steps = 0;

    double updateStart = g_predictionCheck ? getCurrentTimestamp() : 0.0;
    GJBaseGameLayer::update(dt);
    if (g_predictionCheck) {
      g_costCheck.update += getCurrentTimestamp() - updateStart;
    }

    for (int i = 0; i < 2; ++i) {
      auto &state = (i == 0) ? m_fields->p1 : m_fields->p2;
      auto player = (i == 0) ? m_player1 : m_player2;
      if (player) {
        if (state.steps > 0) {
          state.tickTime = state.lastDt;
          state.lastSteps = state.steps;
        } else {
          state.lastSteps = 0;
        }
        sampleAngularVelocity(player, state);
      }
    }

    // Read-only bookkeeping of what GD just did; nothing here feeds back into
    // the game.
    auto &pacer = m_fields->m_pacer;
    float warp = m_gameState.m_timeWarp;
    if (warp != pacer.lastWarp) {
      // the update-delta units changed: the interval must be learned again
      pacer.forget();
      pacer.lastWarp = warp;
    } else if (resuming) {
      pacer.invalidate();
    }
    if (!resuming) {
      pacer.advance(static_cast<double>(dt), m_extraDelta, stepQuantum(),
                    getCurrentTimestamp());
    }
  }

  PlayerObject *createFakePlayer(bool isPlayer2) {

    auto player = PlayerObject::create(1, 1, this, this, true);
    if (player) {
      player->retain();
      player->setVisible(false);
      player->m_isSecondPlayer = isPlayer2;
      player->m_playEffects = false;
      this->addChild(player);
    }
    return player;
  }

  // The next prediction starts from nothing, as at the start of a level.
  void restartPrediction() {
    m_fields->p1 = PlayerState();
    m_fields->p2 = PlayerState();
    // the level clock jumps on a reset: resync the presentation clock
    m_fields->m_pacer.invalidate();
    m_fields->m_objectMotion.clear();
    m_fields->m_cameraTargets.clear();
    m_fields->m_dualAhead = {};
  }

  void visit() override {
    auto playLayer = geode::cast::typeinfo_cast<PlayLayer *>(this);
    if (!playLayer) {
      GJBaseGameLayer::visit();
      return;
    }

    auto hideFakePlayers = [&] {
      if (m_fields->m_fakePlayer1)
        m_fields->m_fakePlayer1->setVisible(false);
      if (m_fields->m_fakePlayer2)
        m_fields->m_fakePlayer2->setVisible(false);
    };
    hideFakePlayers();

    // drawn ahead in one of two ways, see PlatformerChoice
    bool platformer = inPlatformer();

    bool paused = playLayer->getChildByType<PauseLayer>(0) != nullptr ||
                  CCDirector::sharedDirector()
                          ->getRunningScene()
                          ->getChildByType<PauseLayer>(0) != nullptr;

    // While a mirror portal turns the level, GD keeps the icon and the
    // objects at their place on the way to the mirrored level, and the
    // player's place in the level only in m_position.
    bool mirroring = m_gameState.m_tweenActions.find(kMirrorTween) !=
                         m_gameState.m_tweenActions.end() ||
                     isMirrorTurning(m_gameState.m_levelFlipProgress);
    ObjectMotion::MirrorView realMirror = mirrorView();

    if (g_softToggle || paused || (platformer && mirroring)) {
      GJBaseGameLayer::visit();
      return;
    }
    if (g_restartPrediction) {
      g_restartPrediction = false;
      restartPrediction();
    }

    // (the snapshot includes the camera tweens; restoreSimulationState below
    // puts them back whenever anything here could have changed them)
    CostCheck::Cost cost;
    double costStart = g_predictionCheck ? getCurrentTimestamp() : 0.0;
    auto &origGameState = m_fields->m_gameStateSnapshot;
    origGameState.capture(m_gameState);
    if (g_predictionCheck) {
      cost.snapshot = getCurrentTimestamp() - costStart;
    }
    auto origCameraOffset = m_gameState.m_cameraOffset;
    auto origCameraZoom = m_gameState.m_cameraZoom;
    auto origCameraAngle = m_gameState.m_cameraAngle;
    auto origCameraPosition = m_gameState.m_cameraPosition;
    bool origResetActiveObjects = m_resetActiveObjects;

    // The fake players' collision pass (phys::collisionCheckObjects) uses the
    // layer's shared collision scratch buffers. They belong to the real
    // simulation, so their bookkeeping is put back exactly as it was.
    // (a few hundred pointers at most, copied whole so even the slots past the
    // used count are byte-for-byte what the real step left)
    int origSolidCount = m_solidCollisionObjectsCount;
    int origSolidIndex = m_solidCollisionObjectsIndex;
    auto &origSolidObjects = m_fields->m_savedSolidObjects;
    origSolidObjects = m_solidCollisionObjects;
    int origHazardCount = m_hazardCollisionObjectsCount;
    int origHazardIndex = m_hazardCollisionObjectsIndex;
    auto &origHazardObjects = m_fields->m_savedHazardObjects;
    origHazardObjects = m_hazardCollisionObjects;
    // The extrapolated camera update may recompute the camera box in place.
    // OBB2D is a CCNode, so only its plain geometry fields are copied (copying
    // the node itself would duplicate ref-counted pointers).
    struct CameraObbState {
      std::array<CCPoint, 4> corners;
      std::array<CCPoint, 4> positions;
      std::array<CCPoint, 4> edges;
      std::array<double, 2> projections;
      CCPoint center;
    };
    std::optional<CameraObbState> origCameraObb;
    if (m_cameraObb2) {
      origCameraObb = CameraObbState{
          m_cameraObb2->m_corners, m_cameraObb2->m_positions,
          m_cameraObb2->m_edges, m_cameraObb2->m_projections,
          m_cameraObb2->m_center};
    }
    OBB2D *cameraObbNode = m_cameraObb2;

    // Undoes every write the visual simulation can make to state that the
    // real 240 TPS simulation reads: the whole game state, the shared
    // collision buffers and the camera box. Idempotent, so it is safe to run
    // both before the draw and after it.
    auto restoreSimulationState = [&]() {
      double begin = g_predictionCheck ? getCurrentTimestamp() : 0.0;
      origGameState.restore(m_gameState);
      if (g_predictionCheck) {
        cost.snapshot += getCurrentTimestamp() - begin;
      }
      m_solidCollisionObjectsCount = origSolidCount;
      m_solidCollisionObjectsIndex = origSolidIndex;
      m_solidCollisionObjects = origSolidObjects;
      m_hazardCollisionObjectsCount = origHazardCount;
      m_hazardCollisionObjectsIndex = origHazardIndex;
      m_hazardCollisionObjects = origHazardObjects;
      if (origCameraObb && m_cameraObb2 == cameraObbNode) {
        m_cameraObb2->m_corners = origCameraObb->corners;
        m_cameraObb2->m_positions = origCameraObb->positions;
        m_cameraObb2->m_edges = origCameraObb->edges;
        m_cameraObb2->m_projections = origCameraObb->projections;
        m_cameraObb2->m_center = origCameraObb->center;
      }
    };

    bool origPlayerDied = m_playerDied;
    bool hasP1 = m_player1 != nullptr;
    bool hasP2 = m_player2 != nullptr;

    if (m_objectLayer) {
      if (hasP1) {
        if (!m_fields->m_fakePlayer1 ||
            m_fields->m_fakePlayer1->getParent() != this) {
          cleanUpFakePlayer(m_fields->m_fakePlayer1);
          m_fields->m_fakePlayer1 = createFakePlayer(false);
        }
        Bot::get()->trajectory().m_fakePlayer1 = m_fields->m_fakePlayer1;
        Bot::get()->trajectory().unsafeInner()->m_fakePlayer1 =
            m_fields->m_fakePlayer1;
      }
      if (hasP2) {
        if (!m_fields->m_fakePlayer2 ||
            m_fields->m_fakePlayer2->getParent() != this) {
          cleanUpFakePlayer(m_fields->m_fakePlayer2);
          m_fields->m_fakePlayer2 = createFakePlayer(true);
        }
        Bot::get()->trajectory().m_fakePlayer2 = m_fields->m_fakePlayer2;
        Bot::get()->trajectory().unsafeInner()->m_fakePlayer2 =
            m_fields->m_fakePlayer2;
      }
    }
    Bot::get()->trajectory().deactivateAllRemembered();

    CCPoint origP1 = {0, 0};
    CCPoint origP1Rob = {0, 0};
    bool simulatedP1 = false;

    CCPoint origP2 = {0, 0};
    CCPoint origP2Rob = {0, 0};
    bool simulatedP2 = false;

    CCPoint origObj = {0, 0};
    CCPoint camOff = {0, 0};
    bool hasObj = m_objectLayer != nullptr;

    float origObjScaleX = m_objectLayer ? m_objectLayer->getScaleX() : 1.f;
    float origObjScaleY = m_objectLayer ? m_objectLayer->getScaleY() : 1.f;
    float origP1ScaleX = m_player1 ? m_player1->getScaleX() : 1.f;
    float origP1ScaleY = m_player1 ? m_player1->getScaleY() : 1.f;
    float origP2ScaleX = m_player2 ? m_player2->getScaleX() : 1.f;
    float origP2ScaleY = m_player2 ? m_player2->getScaleY() : 1.f;
    float origGroundScaleX = m_groundLayer ? m_groundLayer->getScaleX() : 1.f;
    float origGroundScaleY = m_groundLayer ? m_groundLayer->getScaleY() : 1.f;
    float origGround2ScaleX =
        m_groundLayer2 ? m_groundLayer2->getScaleX() : 1.f;
    float origGround2ScaleY =
        m_groundLayer2 ? m_groundLayer2->getScaleY() : 1.f;
    float origGroundX = m_groundLayer ? m_groundLayer->getPositionX() : 0.f;
    float origGroundY = m_groundLayer ? m_groundLayer->getPositionY() : 0.f;
    float origGround2X = m_groundLayer2 ? m_groundLayer2->getPositionX() : 0.f;
    float origGround2Y = m_groundLayer2 ? m_groundLayer2->getPositionY() : 0.f;
    GroundState groundState1 = saveGroundState(m_groundLayer);
    GroundState groundState2 = saveGroundState(m_groundLayer2);

    auto &savedGroundChildren1 = m_fields->m_savedGround1;
    auto &savedGroundChildren2 = m_fields->m_savedGround2;
    auto &savedMiddleground = m_fields->m_savedMiddleground;
    releaseSavedNodes(savedGroundChildren1); // empty unless a draw was cut off
    releaseSavedNodes(savedGroundChildren2);
    releaseSavedNodes(savedMiddleground);

    saveNodePositionsRecursive(m_groundLayer, savedGroundChildren1);
    saveNodePositionsRecursive(m_groundLayer2, savedGroundChildren2);
    saveNodePositionsRecursive(m_middleground, savedMiddleground);

    float origObjRot = m_objectLayer ? m_objectLayer->getRotation() : 0.f;
    float origGroundRot = m_groundLayer ? m_groundLayer->getRotation() : 0.f;
    float origGround2Rot = m_groundLayer2 ? m_groundLayer2->getRotation() : 0.f;

    if (hasObj) {
      origObj = m_objectLayer->getPosition();
    }

    float origInShaderObjScaleX =
        m_inShaderObjectLayer ? m_inShaderObjectLayer->getScaleX() : 1.f;
    float origInShaderObjScaleY =
        m_inShaderObjectLayer ? m_inShaderObjectLayer->getScaleY() : 1.f;
    float origInShaderObjRot =
        m_inShaderObjectLayer ? m_inShaderObjectLayer->getRotation() : 0.f;
    CCPoint origInShaderObjPos = m_inShaderObjectLayer
                                     ? m_inShaderObjectLayer->getPosition()
                                     : CCPoint{0, 0};

    float origAboveShaderObjScaleX =
        m_aboveShaderObjectLayer ? m_aboveShaderObjectLayer->getScaleX() : 1.f;
    float origAboveShaderObjScaleY =
        m_aboveShaderObjectLayer ? m_aboveShaderObjectLayer->getScaleY() : 1.f;
    float origAboveShaderObjRot = m_aboveShaderObjectLayer
                                      ? m_aboveShaderObjectLayer->getRotation()
                                      : 0.f;
    CCPoint origAboveShaderObjPos =
        m_aboveShaderObjectLayer ? m_aboveShaderObjectLayer->getPosition()
                                 : CCPoint{0, 0};

    CCPoint origBgPos = {0, 0};
    float origBgScaleX = 1.0f;
    float origBgScaleY = 1.0f;
    float origBgRot = 0.0f;
    bool hasBg = m_background != nullptr;
    if (hasBg) {
      origBgPos = m_background->getPosition();
      origBgScaleX = m_background->getScaleX();
      origBgScaleY = m_background->getScaleY();
      origBgRot = m_background->getRotation();
    }

    float xSign = (hasObj && m_objectLayer->getScaleX() < 0) ? -1 : 1;
    bool dead = m_playerDied;
    if (g_predictionCheck && !dead) {
      g_cameraCheck.compare(m_fields->p1.realSteps,
                            m_gameState.m_cameraPosition);
    }

    auto &pacer = m_fields->m_pacer;
    bool usePacer = pacer.valid;

    // How far the render sample sits ahead of the last executed physics step,
    // in update-delta seconds: the unsimulated remainder of the clock plus one
    // display interval (the frame is on screen about one interval later).
    // With the pacer both parts come from the even presentation clock instead
    // of this frame's jittery CPU delta (see FramePacer).
    // The setting scales the constant part only: the remainder of the clock is
    // what makes the movement even. Below 100% a frame can have nothing left
    // to draw ahead, so the movement gets closer to the plain physics steps.
    double advanceCache = -1.0;
    auto renderAdvanceSeconds = [&]() -> double {
      if (m_resumeTimer > 0) {
        return 0.0;
      }
      if (advanceCache >= 0.0) {
        return advanceCache;
      }
      double quantum = stepQuantum();
      double advance;
      if (platformer && m_gameState.m_isDualMode) {
        // GD's list of blocks nearby is that of the last player only. Without
        // it only the part of a step the clock is ahead of the physics: enough
        // for even movement, and never further than the next step.
        advance = usePacer ? pacer.phase : static_cast<double>(m_extraDelta);
        advance = std::isfinite(advance) ? std::clamp(advance, 0.0, quantum)
                                         : 0.0;
        advanceCache = advance;
        return advance;
      }
      if (usePacer) {
        advance = pacer.phase +
                  g_leadScale * std::max(pacer.dtSmooth, 0.5 * quantum);
      } else {
        double frameDt = m_fields->m_frameDt;
        if (!std::isfinite(frameDt) || frameDt < 0.0) {
          frameDt = 0.0;
        }
        frameDt = std::min(frameDt, kMaxFallbackInterval);
        advance = m_extraDelta + g_leadScale * std::max(frameDt, 0.5 * quantum);
      }
      if (!std::isfinite(advance) || advance < 0.0) {
        advance = 0.0;
      } else if (advance > kMaxPredictSeconds) {
        advance = kMaxPredictSeconds;
      }
      if (platformer) {
        advance = std::min(advance, kMaxPlatformerSteps * quantum);
      }
      advanceCache = advance;
      return advance;
    };

    // early-click window, in the same units as renderAdvanceSeconds() / timeScale.
    auto renderStepSeconds = [&](double timeScale) -> double {
      double step = stepQuantum() / timeScale;
      return std::max(step, renderAdvanceSeconds() / timeScale);
    };

    // Update-delta seconds per real second, used to place timestamped clicks
    // inside the extrapolated window. The per-frame estimate swings with the
    // 1/2-step rhythm on non-240-divisible refresh rates; the pacer's long
    // average does not.
    auto resolveTimeScale = [&](const PlayerState &state) -> double {
      if (usePacer && pacer.timeScaleReady()) {
        return pacer.timeScale;
      }
      double timeScale = m_gameState.m_timeWarp;
      if (state.prevTime > 0.0001 && state.lastTime > state.prevTime &&
          state.lastDt > 0.0001f) {
        double diff = state.lastTime - state.prevTime;
        if (diff > 0.001) {
          timeScale = (state.lastDt / 60.0f) / diff;
        }
      }
      if (!std::isfinite(timeScale) || timeScale <= 0.0) {
        timeScale = 1.0;
      }
      return timeScale;
    };

    auto extrapolatePlayer =
        [&](PlayerObject *player, PlayerState &state,
            const std::vector<PlayerButtonCommand> &pendingClicks,
            double tCurrent, double timeScale) {
          double dtSeconds = tCurrent - state.lastTime;
          if (dtSeconds < 0.0)
            dtSeconds = 0.0;

          // Stable: a press and a release placed at the same moment (clicks
          // GD applies at the start of the next update) keep their order.
          std::vector<PlayerButtonCommand> sortedClicks = pendingClicks;
          std::stable_sort(
              sortedClicks.begin(), sortedClicks.end(),
              [](const PlayerButtonCommand &a, const PlayerButtonCommand &b) {
                return a.m_timestamp < b.m_timestamp;
              });

          g_extrapolating = true;

          double currentTime = state.lastTime;
          double targetTime = state.lastTime + dtSeconds;
          // A hit in the prediction never shortens it. It cannot know the next
          // click, so in a tight wave it runs into a wall nearly every frame,
          // and stopping there took most of the lead away.
          state.hitAhead = false;
          m_fields->m_fakeHitHazard = false;

          // direction the wave was really moving in, then after each step
          state.pathCount = 0;
          state.turnCount = 0;
          CCPoint turnOrigin = player->m_position;
          auto verticalSign = [](float dy) {
            return dy > 0.01f ? 1 : (dy < -0.01f ? -1 : 0);
          };
          int waveSign =
              verticalSign(player->getPosition().y - state.lastPos.y);

          // Prediction check: only steps of a prediction no click has
          // changed yet line up one to one with GD's own steps (at time warp
          // 1 or more). Writes only the mod's own record.
          bool recordCheck = (g_predictionCheck || platformer) &&
                             stepQuantum() * kPhysicsTps > 0.999;
          int recordedSteps = 0;
          auto recordStep = [&](CCPoint stepStart, double fraction) {
            recordedSteps++;
            uint64_t step = state.realSteps + recordedSteps;
            // above 240 fps the lead is always a bit short of a whole step
            CCPoint end = player->getPosition();
            CCPoint moved = end - stepStart;
            if (std::hypot(moved.x, moved.y) < 30.f) { // not a teleport
              end = stepStart + moved * static_cast<float>(1.0 / fraction);
            }
            if (platformer && recordedSteps == 1) {
              state.choice.guessFull(step, end);
            }
            if (!g_predictionCheck) {
              return;
            }
            auto &slot = state.predicted[step % state.predicted.size()];
            // keep the earliest prediction of a step: it looked furthest
            // ahead, like the frame that showed it
            if (slot.step == step && slot.epoch == state.inputEpoch) {
              return;
            }
            slot.step = step;
            slot.epoch = state.inputEpoch;
            slot.ahead = recordedSteps;
            slot.drawn = static_cast<float>(fraction);
            slot.holding = isHoldingJump(player);
            g_checkStats.recorded++;
            slot.pos = end;
          };

          auto updatePlayerStep = [&](double dtFrames) {
            float delta = static_cast<float>(dtFrames);

            m_fields->m_enableSolidCollisions = true;

            player->m_playEffects = false;

            if (player->m_collisionLogTop)
              player->m_collisionLogTop->removeAllObjects();
            if (player->m_collisionLogBottom)
              player->m_collisionLogBottom->removeAllObjects();
            if (player->m_collisionLogLeft)
              player->m_collisionLogLeft->removeAllObjects();
            if (player->m_collisionLogRight)
              player->m_collisionLogRight->removeAllObjects();

            int origNoAutoJump = player->m_stateNoAutoJump;
            int origDartSlide = player->m_stateDartSlide;
            int origHitHead = player->m_stateHitHead;
            int origFlipGravity = player->m_stateFlipGravity;
            bool cameFromSlope = player->m_isOnSlope || player->m_wasOnSlope;

            player->update(delta);

            player->m_stateNoAutoJump = origNoAutoJump;
            player->m_stateDartSlide = origDartSlide;
            player->m_stateHitHead = origHitHead;
            player->m_stateFlipGravity = origFlipGravity;

            float yBefore = player->getPositionY();
            double yVelBefore = player->m_yVelocity;
            m_fields->m_teleportYOffset = 0.0;
            phys::teleported = {};

            this->checkCollisions(player, delta, true);
            // (a platformer level has no triggers that go off at a position)
            if (!platformer) {
              phys::checkSpawnObjects(this, player);
            }
            m_fields->m_teleportYOffset += phys::teleported.y;
            // Only when it ran into something deadly: the next click may well
            // avoid that. Otherwise GD really sets the icon on the block (the
            // end of a slope, the edge of a block).
            if (m_fields->m_fakeHitHazard && !player->m_isOnSlope &&
                !cameFromSlope && player->m_stateDartSlide <= 0) {
              float yAfter = player->getPositionY();
              float pushOutY = yAfter - yBefore - m_fields->m_teleportYOffset;

              if (player->m_lastCollisionLeft > 0 ||
                  player->m_lastCollisionRight > 0) {
                if (pushOutY > 0.01f && yVelBefore > 0.05) {
                  float targetY = yBefore + m_fields->m_teleportYOffset;
                  player->setPositionY(targetY);
                  player->m_position.y = targetY;
                  player->m_yVelocity = yVelBefore;
                } else if (pushOutY < -0.01f && yVelBefore < -0.05) {
                  float targetY = yBefore + m_fields->m_teleportYOffset;
                  player->setPositionY(targetY);
                  player->m_position.y = targetY;
                  player->m_yVelocity = yVelBefore;
                }
              }
            }

            player->m_isDead = false;
          };

          // P2 is predicted after P1 and knows this frame's prediction of it;
          // P1 uses what P2's prediction of the last frame still has ahead.
          bool isP2 = &state == &m_fields->p2;
          auto &own = m_fields->m_dualAhead[isP2 ? 1 : 0];
          own = {};
          auto other = m_fields->m_dualAhead[isP2 ? 0 : 1];
          double clock = m_fields->p1.simulated;
          bool dual = m_gameState.m_isDualMode;
          if (!dual || other.speedTime <= clock) {
            other.speed = 0.f; // none, or the real players have it already
          }
          if (!dual || other.flipTime < clock ||
              (!isP2 && other.flipTime == clock)) {
            other.flips = false;
          }
          phys::linkedFlip = {};

          auto applyOther = [&]() {
            if (other.speed != 0.f && other.speedTime <= clock + 1e-9) {
              phys::applySpeed(player, other.speed);
              other.speed = 0.f;
            }
            // (the clocks of the two differ by microseconds at a click)
            if (other.flips && other.flipTime <= clock + 1e-4) {
              phys::flipGravityInner(player, other.upsideDown);
              other.flips = false;
            }
          };
          auto noteLinkedFlip = [&]() {
            if (phys::linkedFlip.pending) {
              own.flips = true;
              own.upsideDown = phys::linkedFlip.upsideDown;
              own.flipTime = clock;
              phys::linkedFlip = {};
            }
          };

          auto updatePlayerSubstepped = [&](double dtFrames) {
            constexpr double kStepFrames = 0.25;
            double remaining = dtFrames;
            while (remaining > 1e-9) {
              double chunk = std::min(remaining, kStepFrames);
              applyOther();
              clock += chunk / 60.0;
              phys::speedChange = 0.f;
              CCPoint stepStart = player->m_position;
              CCPoint checkStart = player->getPosition();
              bool wasWave = player->m_isDart;
              updatePlayerStep(chunk);
              if (phys::speedChange != 0.f) {
                own.speed = phys::speedChange;
                own.speedTime = clock;
              }
              noteLinkedFlip();
              if (wasWave && player->m_isDart && !player->m_isSideways) {
                CCPoint moved = player->m_position - stepStart;
                int sign = verticalSign(moved.y);
                // a jump this far is a teleport, not a turn
                if (sign != waveSign && std::fabs(moved.y) < 30.f &&
                    std::fabs(moved.x) < 30.f &&
                    state.turnCount < static_cast<int>(state.turns.size())) {
                  state.turns[state.turnCount++] = stepStart - turnOrigin;
                }
                waveSign = sign;
              }
              if (state.pathCount == static_cast<int>(state.path.size())) {
                auto &last = state.path.back(); // full: stretch the last piece
                last = {player->getPosition(), player->m_position,
                        last.frames + chunk,
                        last.cameraCue | phys::teleported.cameraCue};
              } else {
                state.path[state.pathCount++] = {
                    player->getPosition(), player->m_position, chunk,
                    phys::teleported.cameraCue};
              }
              remaining -= chunk;
              if (m_fields->m_fakeHitHazard) {
                m_fields->m_fakeHitHazard = false;
                state.hitAhead = true;
              }
              if (recordCheck && chunk >= 0.8 * kStepFrames) {
                recordStep(checkStart, chunk / kStepFrames);
              }
              if (chunk < kStepFrames) {
                recordCheck = false;
              }
            }
          };

          for (const auto &cmd : sortedClicks) {
            if (cmd.m_timestamp >= currentTime && cmd.m_timestamp < targetTime) {
              double dt = (cmd.m_timestamp - currentTime) * timeScale;
              double dtFrames = dt * 60.0;

              // no zero-length physics step for a click at the start
              if (dtFrames > 0.0) {
                updatePlayerSubstepped(dtFrames);
              }

              currentTime = cmd.m_timestamp;
              recordCheck = false; // the path from here depends on the click

              applyOther();
              if (cmd.m_isPush) {
                extrapolatePushButton(player, cmd.m_button);
              } else {
                extrapolateReleaseButton(player, cmd.m_button);
              }
              noteLinkedFlip();
            }
          }

          if (targetTime > currentTime) {
            double dt = (targetTime - currentTime) * timeScale;
            double dtFrames = dt * 60.0;

            updatePlayerSubstepped(dtFrames);
          }

          player->m_isDead = false;
          m_fields->m_fakeHitHazard = false;

          g_extrapolating = false;
        };

    // both rotation axes are kept: restoring through setRotation() would
    // overwrite rotationY with rotationX if they ever differ
    float origP1RotX = 0.f;
    float origP1RotY = 0.f;
    float origP2RotX = 0.f;
    float origP2RotY = 0.f;
    bool rotatedP1 = false;
    bool rotatedP2 = false;
    bool resizedP1 = false;
    bool resizedP2 = false;
    // the wave trail's live end, as GD left it (it is moved with the icon)
    CCPoint origP1TrailEnd = {0, 0};
    CCPoint origP2TrailEnd = {0, 0};
    bool trailMovedP1 = false;
    bool trailMovedP2 = false;
    int trailTurnsP1 = 0; // points added for the draw, taken off after it
    int trailTurnsP2 = 0;
    // icon trail and ship fire of P1, then of P2
    StreakHead streakHeads[4];

    // Shared by P1 and P2; only the click filter differs.
    auto extrapolateRealPlayer = [&](bool isP2) {
      PlayerObject *real = isP2 ? m_player2 : m_player1;
      PlayerObject *fake =
          isP2 ? m_fields->m_fakePlayer2 : m_fields->m_fakePlayer1;
      auto &state = isP2 ? m_fields->p2 : m_fields->p1;
      if (state.lastTime == 0 || dead) {
        return;
      }

      double timeScale = resolveTimeScale(state);
      double dtSeconds = renderAdvanceSeconds() / timeScale;
      double tCurrentClamped = state.lastTime + dtSeconds;

      if (!(dtSeconds >= 0.0 && dtSeconds < 2.0)) {
        return;
      }
      // GD does not keep a locked player's place in the level up to date
      if (mirroring && real->m_isLocked) {
        return;
      }

      CCPoint movedNow = {0, 0};
      CCPoint movedBefore = {0, 0};
      if (platformer &&
          (renderAdvanceSeconds() <= 1e-7 ||
           !platformerSteps(real, state, movedNow, movedBefore))) {
        return;
      }

      CCPoint &origPos = isP2 ? origP2 : origP1;
      CCPoint &origRob = isP2 ? origP2Rob : origP1Rob;
      origPos = real->getPosition();
      origRob = real->m_position;
      (isP2 ? simulatedP2 : simulatedP1) = true;

      auto predictPlatformer = [&]() {
        double quantum = stepQuantum();
        double left = renderAdvanceSeconds() / quantum; // in steps
        bool sideways = real->m_isSideways;
        bool stops = !m_gameState.m_isDualMode;
        auto stepAhead = [&](int ahead) {
          return CCPoint(
              platformerGlide(movedNow.x, movedBefore.x, ahead, sideways),
              platformerGlide(movedNow.y, movedBefore.y, ahead, !sideways));
        };
        CCPoint moved = {0, 0};
        double done = 0.0;
        state.pathCount = 0;
        state.turnCount = 0;
        state.hitAhead = false;
        for (int i = 1; left > 1e-6 && i <= kMaxPlatformerSteps + 1; ++i) {
          double part = std::min(left, 1.0);
          moved = moved + stepAhead(i) * static_cast<float>(part);
          left -= part;
          done += part;
          CCPoint shift = stops ? stopAtSolids(real, moved, done) : moved;
          state.path[state.pathCount++] = {origPos + shift, origRob + shift,
                                           part * quantum * 60.0, 0};
        }
        if (quantum * kPhysicsTps > 0.999) {
          CCPoint next = stepAhead(1);
          if (stops) {
            next = stopAtSolids(real, next, 1.0);
          }
          uint64_t step = state.realSteps + 1;
          state.choice.guessSimple(step, state.inputEpoch, heldButtons(real),
                                   origPos + next);
          if (!g_predictionCheck || state.choice.useFull) {
            return;
          }
          auto &slot = state.predicted[step % state.predicted.size()];
          if (slot.step != step || slot.epoch != state.inputEpoch) {
            g_checkStats.recorded++;
          }
          slot = {step, state.inputEpoch, 1, 1.f, isHoldingJump(real),
                  origPos + next};
        }
      };

      auto predictWithFake = [&]() {
        std::vector<PlayerButtonCommand> pendingClicks;
        bool isTwoPlayer = m_levelSettings && m_levelSettings->m_twoPlayerMode;
        auto isTarget = [&](const PlayerButtonCommand &cmd) {
          return isP2 ? (cmd.m_isPlayer2 || !isTwoPlayer)
                      : (!cmd.m_isPlayer2 || !isTwoPlayer);
        };
        if (cbfActive()) {
          // Click Between Frames (it exists on all five platforms): every click
          // at its own timestamp, brought onto the mod's clock first
          if (!collectEarlyClicks(pendingClicks, tCurrentClamped, state.lastTime,
                                  dtSeconds, renderStepSeconds(timeScale), isP2,
                                  isTwoPlayer)) {
            double offset = inputClockOffset();
            for (auto cmd : m_queuedButtons) {
              if (!isTarget(cmd)) {
                continue;
              }
              cmd.m_timestamp = clickTimeOnOurClock(
                  cmd.m_timestamp, state.lastTime, tCurrentClamped, offset);
              if (cmd.m_timestamp >= state.lastTime &&
                  cmd.m_timestamp <= tCurrentClamped) {
                pendingClicks.push_back(cmd);
              }
            }
          }
        } else {
          collectQueuedClicks(pendingClicks, state.lastTime, tCurrentClamped,
                              timeScale, isTarget);
        }

        syncFakePlayer(fake, real);
        // A speed portal touched in the last physics step: GD changes the speed
        // at the start of the next one, so the prediction starts with it.
        if (m_gameState.m_timeModRelated != 0.f) {
          phys::applySpeed(fake, m_gameState.m_timeModRelated);
        }
        if (mirroring) {
          // the prediction starts from the player's place in the level
          double back = real->m_position.x - real->getPositionX();
          fake->setPosition(real->m_position);
          if (std::fabs(real->m_positionX - real->getPositionX()) < 0.01) {
            fake->m_positionX = real->m_positionX + back;
            fake->m_unmodifiedPositionX =
                real->m_unmodifiedPositionX + static_cast<float>(back);
          }
        }

        extrapolatePlayer(fake, state, pendingClicks, tCurrentClamped,
                          timeScale);
      };

      CCPoint fakePos = origPos;
      CCPoint fakeRobPos = origRob;
      if (!platformer) {
        predictWithFake();
        fakePos = fake->getPosition();
        fakeRobPos = fake->m_position;
      } else {
        // The simple way first: it reads GD's list of blocks nearby, which the
        // simulated player overwrites (it is put back below). Its path is kept
        // in case it is the one to draw.
        predictPlatformer();
        std::array<PlayerState::PathPoint, kMaxPlatformerSteps + 1> path;
        int pathCount = std::min<int>(state.pathCount,
                                      static_cast<int>(path.size()));
        std::copy_n(state.path.begin(), pathCount, path.begin());
        PlayerObject *copy = fake;
        fake = real; // nothing below writes to it
        bool simulate = copy && !m_gameState.m_isDualMode && !real->m_isLocked;
        if (simulate) {
          fake = copy;
          predictWithFake();
          fakePos = fake->getPosition();
          fakeRobPos = fake->m_position;
        }
        if (!simulate || !state.choice.useFull) {
          fake = real;
          fakePos = origPos;
          fakeRobPos = origRob;
          std::copy_n(path.begin(), pathCount, state.path.begin());
          state.pathCount = pathCount;
          state.turnCount = 0;
          state.hitAhead = false;
        }
        if (fake == real && state.pathCount > 0) {
          fakePos = state.path[state.pathCount - 1].pos;
          fakeRobPos = state.path[state.pathCount - 1].robPos;
        }
      }
      // A wave sliding along a surface (D block) keeps its drawn height.
      // Only while it really slides: its height did not change over the last
      // physics steps. Some levels make a D block follow the wave all the
      // way; there the wave flies diagonally while touching it and must be
      // extrapolated in both directions.
      // The same on a slope that moves along (see PlayerState::noteSlope).
      bool slides = real->m_stateDartSlide > 0 && !real->m_isOnSlope &&
                    std::fabs(origPos.y - state.lastPos.y) < 0.01f;
      if (slides || state.keepsHeight(real)) {
        if (g_predictionCheck) {
          // compare what is drawn
          for (auto &slot : state.predicted) {
            if (slot.step > state.realSteps) {
              slot.pos.y = origPos.y;
            }
          }
        }
        fakePos.y = origPos.y;
        fakeRobPos.y = origRob.y;
        for (int i = 0; i < state.pathCount; ++i) {
          state.path[i].pos.y = origPos.y;
          state.path[i].robPos.y = origRob.y;
        }
      }
      // CCNode level: moves the drawn icon only, never PlayerObject's own
      // setPosition (which updates the hitbox state)
      real->CCNode::setPosition(fakePos);
      real->m_position = fakeRobPos;

      // A size portal on the predicted path: the drawn position is already
      // that of the new size, so the icon is drawn in it too. CCSprite's
      // setters change the drawing only, not the hitbox.
      if (real->m_vehicleSize > 0.f && fake->m_vehicleSize > 0.f &&
          fake->m_vehicleSize != real->m_vehicleSize) {
        float scale = fake->m_vehicleSize / real->m_vehicleSize;
        real->CCSprite::setScaleX((isP2 ? origP2ScaleX : origP1ScaleX) * scale);
        real->CCSprite::setScaleY((isP2 ? origP2ScaleY : origP1ScaleY) * scale);
        (isP2 ? resizedP2 : resizedP1) = true;
      }

      // The wave trail is drawn from its points to a live end GD places on
      // the player at each physics step, and its scheduled rebuild ran before
      // this draw. Without this the icon is drawn ahead of the trail's end,
      // by a gap that changes every frame. The live end moves by the same
      // amount as the icon, with a point wherever the predicted path turns on
      // the way, and the trail's drawing is rebuilt; all of it is put back
      // after the draw. The player's state is untouched.
      // (GD lets go of the trails while a mirror portal turns the level.)
      HardStreak *trail = real->m_waveTrail;
      if (!mirroring && real->m_isDart && trail && trail->m_drawStreak &&
          trail->m_pointArray && trail->m_pointArray->count() > 0) {
        CCPoint shift = fakeRobPos - origRob;
        if (std::isfinite(shift.x) && std::isfinite(shift.y) &&
            (shift.x != 0.f || shift.y != 0.f)) {
          CCPoint &origEnd = isP2 ? origP2TrailEnd : origP1TrailEnd;
          origEnd = trail->m_currentPoint;
          bool held = fakePos.y == origPos.y; // sliding: drawn straight
          int turns = held ? 0 : state.turnCount;
          for (int i = 0; i < turns; ++i) {
            trail->addPoint(origEnd + state.turns[i]);
          }
          (isP2 ? trailTurnsP2 : trailTurnsP1) = turns;
          trail->m_currentPoint = origEnd + shift;
          trail->updateStroke(0.f);
          (isP2 ? trailMovedP2 : trailMovedP1) = true;
        }
      }

      // the icon trail (every game mode) and the ship / UFO / swing fire
      // (at a mirror portal: below, once the camera is known)
      if (!mirroring) {
        CCPoint shift = fakeRobPos - origRob;
        if (std::isfinite(shift.x) && std::isfinite(shift.y) &&
            (shift.x != 0.f || shift.y != 0.f)) {
          int base = isP2 ? 2 : 0;
          shiftStreakHead(real->m_regularTrail, shift, streakHeads[base]);
          shiftStreakHead(real->m_shipStreak, shift, streakHeads[base + 1]);
        }
      }

      // Same treatment for the icon angle, in every game mode.
      // CCSprite::setRotation skips GameObject / PlayerObject::setRotation, so
      // the oriented hitbox is untouched.
      double units = (tCurrentClamped - state.lastTime) * timeScale;
      double lead = rotationLead(real, fake, state, units);
      if (lead != 0.0) {
        float &origRotX = isP2 ? origP2RotX : origP1RotX;
        float &origRotY = isP2 ? origP2RotY : origP1RotY;
        origRotX = real->getRotationX();
        origRotY = real->getRotationY();
        real->CCSprite::setRotationX(origRotX + static_cast<float>(lead));
        real->CCSprite::setRotationY(origRotY + static_cast<float>(lead));
        (isP2 ? rotatedP2 : rotatedP1) = true;
      }
    };

    if (hasP1 && (platformer || m_fields->m_fakePlayer1)) {
      extrapolateRealPlayer(false);
    }
    if (hasP2 && (platformer || m_fields->m_fakePlayer2) &&
        m_gameState.m_isDualMode) {
      extrapolateRealPlayer(true);
    }

    // Whatever the fake players' collision / trigger pass touched in the
    // layer is put back before anything else runs, so the camera below starts
    // from the real state too. Only the drawn nodes stay moved.
    if (simulatedP1 || simulatedP2) {
      restoreSimulationState();
    }

    bool cameraExtrapolated = false;
    CameraState camState;

    // Puts back everything the extrapolated updateCamera() moved: the camera
    // fields, the game state (camera tweens included) and every layer the
    // camera drags along.
    // After the draw the game state is skipped here: restoreSimulationState()
    // runs right after and restores it anyway (copying it is not free).
    auto restoreCameraVisuals = [&](bool restoreGameState) {
      restoreCameraState(camState);
      if (restoreGameState) {
        origGameState.restore(m_gameState);
      }

      if (hasObj) {
        restoreNode(m_objectLayer, origObj, origObjRot, origObjScaleX,
                    origObjScaleY);
      }
      restoreGroundState(m_groundLayer, groundState1);
      restoreGroundState(m_groundLayer2, groundState2);

      restoreNodePositions(savedGroundChildren1, m_groundLayer);
      restoreNodePositions(savedGroundChildren2, m_groundLayer2);
      restoreNodePositions(savedMiddleground, m_middleground);

      if (hasBg) {
        restoreNode(m_background, origBgPos, origBgRot, origBgScaleX,
                    origBgScaleY);
      }

      if (m_inShaderObjectLayer) {
        restoreNode(m_inShaderObjectLayer, origInShaderObjPos,
                    origInShaderObjRot, origInShaderObjScaleX,
                    origInShaderObjScaleY);
      }
      if (m_aboveShaderObjectLayer) {
        restoreNode(m_aboveShaderObjectLayer, origAboveShaderObjPos,
                    origAboveShaderObjRot, origAboveShaderObjScaleX,
                    origAboveShaderObjScaleY);
      }
    };

    // The camera follows the drawn players, so it only moves ahead when they
    // did. Otherwise it runs ahead of an icon left at its physics position
    // (or, in dual mode, of the one player that was not moved) and the icon
    // visibly jumps back and forth on screen.
    bool dualActive = hasP2 && m_gameState.m_isDualMode;
    bool playersAhead = simulatedP1 && (!dualActive || simulatedP2);

    if (hasObj && !dead && playersAhead) {
      double advanceSeconds = renderAdvanceSeconds();

      if (advanceSeconds > 0.0) {
        camState = saveCameraState();
        cameraExtrapolated = true;
        CCPoint camBefore = m_gameState.m_cameraPosition;

        // only the camera tweens run ahead; the rest are dropped in place (the
        // game state is restored from the snapshot afterwards), so no new map
        // is built every frame
        std::erase_if(m_gameState.m_tweenActions, [](const auto &entry) {
          int actionID = entry.first;
          bool camera = actionID == 1 || actionID == 2 || actionID == 7 ||
                        (actionID >= 10 && actionID <= 19) ||
                        actionID == 21 || actionID == 22;
          return !camera;
        });

        // The camera covers the same time as the players, so it (and the ground
        // / background it drags along) moves with the icon instead of against
        // it. It is stepped the way GD does it: one physics step at a time,
        // each with the icon where it is in that step. One long step would
        // ease too far, more so the longer the lead (low refresh rates).
        // GD gives the tweens seconds but the camera 60ths of a second.
        auto stepCamera = [&](double frames, int cameraCue) {
          // what GD does to the camera when the player uses a teleport portal
          if (cameraCue & phys::kCameraEase) {
            m_gameState.m_teleportCameraEaseTimer = 0.5f;
          }
          if (cameraCue & phys::kCameraInstant) {
            m_gameState.m_instantExitStaticCameraX = true;
            m_gameState.m_instantExitStaticCameraY = true;
          }
          if ((cameraCue & phys::kCameraCheckLimit) &&
              m_gameState.m_staticCameraActive.y == 0.f &&
              !m_player1->m_isSideways) {
            // out of view after the teleport: the camera jumps there
            float margin = (cameraCue & phys::kCameraEase) ? 180.f : 60.f;
            float height = CCDirector::sharedDirector()->getWinSize().height;
            float y = m_player1->getPositionY();
            float bottom = m_gameState.m_cameraPosition.y;
            if (y > bottom + height + margin || y < bottom - margin) {
              m_gameState.m_instantExitStaticCameraY = true;
              this->updateCamera(0.f);
            }
          }
#ifndef GEODE_IS_IOS
          // GJGameState::updateTweenActions has no iOS address in the 2.2091
          // bindings yet; there the camera tweens just are not extrapolated
          float mirrorBefore = m_gameState.m_levelFlipProgress;
          m_gameState.updateTweenActions(static_cast<float>(frames / 60.0));
          // Never to the end of a mirror portal's transition: there GD turns
          // the level over for real, which only its own update may do.
          float &mirrorNow = m_gameState.m_levelFlipProgress;
          if (mirrorNow != mirrorBefore && !isMirrorTurning(mirrorNow)) {
            mirrorNow = std::fabs(mirrorNow - mirrorBefore) > 0.5f
                            ? mirrorBefore
                            : (mirrorNow >= 1.f ? 0.9999f : 0.0001f);
          }
#endif
          this->updateCamera(static_cast<float>(frames));
        };
        // an object the camera follows goes ahead together with the icon
        auto stepWithTargets = [&](CCPoint icon, double covered, double frames,
                                   int cameraCue) {
          m_fields->m_cameraTargets.during(
              m_fields->m_objectMotion,
              icon - (mirroring ? origP1Rob : origP1),
              covered / 60.0 / stepQuantum(),
              [&]() { stepCamera(frames, cameraCue); });
        };
        auto &path = m_fields->p1;
        g_extrapolating = true;
        if (path.pathCount > 0) {
          CCPoint drawnPos = m_player1->getPosition();
          CCPoint drawnRob = m_player1->m_position;
          // a very long lead (below 30 fps) takes two steps or more at once
          int stride = (path.pathCount + kMaxCameraSteps - 1) / kMaxCameraSteps;
          double frames = 0.0;
          double covered = 0.0;
          int cameraCue = 0;
          for (int i = 0; i < path.pathCount; ++i) {
            frames += path.path[i].frames;
            covered += path.path[i].frames;
            cameraCue |= path.path[i].cameraCue;
            if ((i + 1) % stride != 0 && i + 1 < path.pathCount) {
              continue;
            }
            m_player1->CCNode::setPosition(path.path[i].pos);
            m_player1->m_position = path.path[i].robPos;
            stepWithTargets(path.path[i].pos, covered, frames, cameraCue);
            if (g_predictionCheck && i == 0 && frames >= 0.2 &&
                frames <= 0.25) {
              g_cameraCheck.predicted(path.realSteps + 1, camBefore,
                                      m_gameState.m_cameraPosition,
                                      0.25 / frames);
            }
            frames = 0.0;
            cameraCue = 0;
          }
          m_player1->CCNode::setPosition(drawnPos);
          m_player1->m_position = drawnRob;
        } else {
          double frames = advanceSeconds * 60.0;
          stepWithTargets(m_player1->getPosition(), frames, frames, 0);
        }
        g_extrapolating = false;

        // Sanity check before anything is drawn. A camera that moved much
        // further than the icons it follows (or produced NaN) would show for
        // one frame and snap back on the next: draw this frame with the
        // physics camera instead.
        CCPoint camAfter = m_gameState.m_cameraPosition;
        double camShift = std::hypot(static_cast<double>(camAfter.x - camBefore.x),
                                     static_cast<double>(camAfter.y - camBefore.y));
        double playerShift = 0.0;
        if (simulatedP1) {
          CCPoint p = m_player1->getPosition() - (mirroring ? origP1Rob : origP1);
          playerShift =
              std::hypot(static_cast<double>(p.x), static_cast<double>(p.y));
        }
        if (simulatedP2 && m_player2) {
          CCPoint p = m_player2->getPosition() - (mirroring ? origP2Rob : origP2);
          playerShift = std::max(playerShift,
                                 std::hypot(static_cast<double>(p.x),
                                            static_cast<double>(p.y)));
        }
        double bound = 2.0 * playerShift + kMaxCameraSpeed * advanceSeconds +
                       kCameraSlack;
        float zoom = m_gameState.m_cameraZoom;
        float angle = m_gameState.m_cameraAngle;
        bool sane = std::isfinite(camAfter.x) && std::isfinite(camAfter.y) &&
                    std::isfinite(zoom) && zoom > 0.f &&
                    std::isfinite(angle) && std::isfinite(camShift) &&
                    camShift <= bound;
        if (!sane) {
          restoreCameraVisuals(true);
          cameraExtrapolated = false;
        }
      }
    }

    CCPoint aheadP1 = {0, 0}; // how far ahead P1 is, in the level
    if (simulatedP1) {
      aheadP1 = m_player1->getPosition() - (mirroring ? origP1Rob : origP1);
    }

    // The icons at their place on the way to the mirrored level, for the
    // camera and the transition this frame is drawn with. Like GD, both
    // players move by what player 1 has to.
    ObjectMotion::MirrorView drawnMirror = mirrorView();
    if (mirroring && (simulatedP1 || simulatedP2)) {
      double x = simulatedP1 || !hasP1 ? 0.0 : m_player1->m_position.x;
      if (simulatedP1) {
        x = m_player1->getPositionX();
      }
      float offset = static_cast<float>(drawnMirror.offset(x));
      auto mirrorIcon = [&](PlayerObject *player, const CCPoint &before,
                            StreakHead *heads) {
        CCPoint drawn = player->getPosition();
        drawn.x += offset;
        if (!std::isfinite(drawn.x)) {
          drawn = before;
        }
        player->CCNode::setPosition(drawn);
        CCPoint shift = drawn - before;
        shiftStreakHead(player->m_regularTrail, shift, heads[0]);
        shiftStreakHead(player->m_shipStreak, shift, heads[1]);
      };
      if (simulatedP1) {
        mirrorIcon(m_player1, origP1, streakHeads);
      }
      if (simulatedP2) {
        mirrorIcon(m_player2, origP2, streakHeads + 2);
      }
    }

    if (g_predictionCheck && simulatedP1 && !dead && m_resumeTimer <= 0 &&
        !mirroring && !m_player1->m_isLocked) {
      CCPoint drawnCam = m_gameState.m_cameraPosition;
      CCPoint realCam =
          cameraExtrapolated ? camState.cameraPosition : drawnCam;
      g_leadCheck.addFrame(origP1, m_player1->getPosition(), realCam, drawnCam,
                           renderAdvanceSeconds(), m_fields->m_frameDt,
                           m_fields->p1.hitAhead, cameraExtrapolated);
      double plainLead =
          m_extraDelta +
          g_leadScale * std::max(m_fields->m_frameDt, 0.5 * stepQuantum());
      g_timingCheck.add(getCurrentTimestamp(), m_fields->p1.simulated,
                        renderAdvanceSeconds(), plainLead,
                        usePacer && pacer.regular);
    }

    // objects moved by triggers go ahead together with the camera
    auto &objectMotion = m_fields->m_objectMotion;
    double objectTime = 0.0;
    auto &loadGuard = m_fields->m_loadGuard;
    if (cameraExtrapolated && simulatedP1) {
      double begin = getCurrentTimestamp();
      if (mirroring) {
        objectMotion.mirror(m_activeObjects, m_activeObjectsCount, realMirror,
                            drawnMirror);
      }
      objectMotion.shift(aheadP1,
                         m_gameState.m_cameraPosition - camState.cameraPosition,
                         renderAdvanceSeconds() / stepQuantum(),
                         1.0 - 2.0 * drawnMirror.turn, loadGuard.light);
      objectTime = getCurrentTimestamp() - begin;
      loadGuard.add(objectTime);
    }

    hideFakePlayers();
    double drawStart = g_predictionCheck ? getCurrentTimestamp() : 0.0;
    GJBaseGameLayer::visit();
    if (g_predictionCheck) {
      cost.draw = getCurrentTimestamp() - drawStart;
    }

    if (!objectMotion.shifted.empty() || !objectMotion.rotated.empty() ||
        !objectMotion.scaled.empty()) {
      double begin = getCurrentTimestamp();
      size_t count = objectMotion.shifted.size();
      size_t turned = objectMotion.rotated.size();
      objectMotion.restore();
      double restored = getCurrentTimestamp() - begin;
      loadGuard.add(restored);
      if (g_predictionCheck) {
        g_objectCheck.add(count, turned, objectTime + restored);
      }
    }
    if (g_predictionCheck && loadGuard.light) {
      g_objectCheck.lightFrames++;
    }
    loadGuard.endFrame(getCurrentTimestamp());

    if (cameraExtrapolated) {
      // the camera only moves ahead with simulated players, so
      // restoreSimulationState() always follows and restores the game state
      restoreCameraVisuals(false);
    }
    if (simulatedP1 || simulatedP2 || cameraExtrapolated) {
      restoreSimulationState();
    }
    releaseSavedNodes(savedGroundChildren1);
    releaseSavedNodes(savedGroundChildren2);
    releaseSavedNodes(savedMiddleground);

    // put the real players back exactly as physics left them
    if (hasP1 && simulatedP1) {
      m_player1->CCNode::setPosition(origP1);
      m_player1->m_position = origP1Rob;
      if (rotatedP1) {
        m_player1->CCSprite::setRotationX(origP1RotX);
        m_player1->CCSprite::setRotationY(origP1RotY);
      }
      if (resizedP1) {
        m_player1->CCSprite::setScaleX(origP1ScaleX);
        m_player1->CCSprite::setScaleY(origP1ScaleY);
      }
    }
    for (auto &head : streakHeads) {
      restoreStreakHead(head);
    }
    if (trailMovedP1 && m_player1 && m_player1->m_waveTrail) {
      for (int i = 0; i < trailTurnsP1; ++i) {
        m_player1->m_waveTrail->m_pointArray->removeLastObject();
      }
      m_player1->m_waveTrail->m_currentPoint = origP1TrailEnd;
      m_player1->m_waveTrail->updateStroke(0.f);
    }
    if (trailMovedP2 && m_player2 && m_player2->m_waveTrail) {
      for (int i = 0; i < trailTurnsP2; ++i) {
        m_player2->m_waveTrail->m_pointArray->removeLastObject();
      }
      m_player2->m_waveTrail->m_currentPoint = origP2TrailEnd;
      m_player2->m_waveTrail->updateStroke(0.f);
    }
    if (hasP2 && simulatedP2) {
      m_player2->CCNode::setPosition(origP2);
      m_player2->m_position = origP2Rob;
      if (rotatedP2) {
        m_player2->CCSprite::setRotationX(origP2RotX);
        m_player2->CCSprite::setRotationY(origP2RotY);
      }
      if (resizedP2) {
        m_player2->CCSprite::setScaleX(origP2ScaleX);
        m_player2->CCSprite::setScaleY(origP2ScaleY);
      }
    }

    m_playerDied = origPlayerDied;

    m_resetActiveObjects = origResetActiveObjects;
    if (!cameraExtrapolated) {
      m_gameState.m_cameraOffset = origCameraOffset;
      m_gameState.m_cameraZoom = origCameraZoom;
      m_gameState.m_cameraAngle = origCameraAngle;
      m_gameState.m_cameraPosition = origCameraPosition;
    }

    m_fields->p1.steps = 0;
    m_fields->p2.steps = 0;
    if (g_predictionCheck) {
      cost.own = getCurrentTimestamp() - costStart - cost.draw;
      g_costCheck.add(costStart, cost, hasP1 ? origP1.x : 0.f,
                      m_fields->p1.simulated);
    }
  }
};

static bool isFakePlayer(PlayerObject *player) {
  return Bot::get()->trajectory().isFakePlayer(player);
}

class $modify(MyPlayer, PlayerObject) {
  static void onModify(auto &self) {
    (void)self.setHookPriority("PlayerObject::update", Priority::VeryEarly);
    (void)self.setHookPriorityPre("PlayerObject::playDeathEffect",
                                  Priority::First - 100);
    (void)self.setHookPriority("PlayerObject::ringJump", Priority::VeryEarly);
    (void)self.setHookPriority("PlayerObject::bumpPlayer", Priority::VeryEarly);
    (void)self.setHookPriority("PlayerObject::propellPlayer",
                               Priority::VeryEarly);
    (void)self.setHookPriority("PlayerObject::startDashing",
                               Priority::VeryEarly);
    (void)self.setHookPriority("PlayerObject::spiderTestJumpInternal",
                               Priority::VeryEarly);
    (void)self.setHookPriority("PlayerObject::stopDashing",
                               Priority::VeryEarly);
  }

  void ringJump(RingObject *ring, bool unk) {
    if (g_softToggle) {
      PlayerObject::ringJump(ring, unk);
      return;
    }
    if (isFakePlayer(this)) {
      phys::ringJump(this, ring);
    } else {
      PlayerObject::ringJump(ring, unk);
    }
  }

  void bumpPlayer(float force, int objectType, bool playEffect,
                  GameObject *object) {
    if (g_softToggle) {
      PlayerObject::bumpPlayer(force, objectType, playEffect, object);
      return;
    }
    if (isFakePlayer(this)) {
      phys::bumpPlayer(this, force, objectType, playEffect, object);
    } else {
      PlayerObject::bumpPlayer(force, objectType, playEffect, object);
    }
  }

  void propellPlayer(float force, bool dontPlayEffect, int objectType) {
    if (g_softToggle) {
      PlayerObject::propellPlayer(force, dontPlayEffect, objectType);
      return;
    }
    if (isFakePlayer(this)) {
      phys::propellPlayer(this, force, dontPlayEffect, objectType);
    } else {
      PlayerObject::propellPlayer(force, dontPlayEffect, objectType);
    }
  }

  void startDashing(DashRingObject *obj) {
    if (g_softToggle) {
      PlayerObject::startDashing(obj);
      return;
    }
    if (isFakePlayer(this)) {
      phys::startDashing(this, obj);
    } else {
      PlayerObject::startDashing(obj);
    }
  }

  // every platform has this function in the 2.2091 bindings; before, only
  // Windows sent the fake player through the safe copy
  void stopDashing() {
    if (g_softToggle) {
      PlayerObject::stopDashing();
      return;
    }
    if (isFakePlayer(this)) {
      phys::stopDashing(this);
    } else {
      PlayerObject::stopDashing();
    }
  }

  void playDeathEffect() {
    if (g_softToggle) {
      PlayerObject::playDeathEffect();
      return;
    }
    if (g_extrapolating || isFakePlayer(this)) {
      return;
    }
    PlayerObject::playDeathEffect();
  }

  // A fake player's jump (GD's own jump code runs in its update) must not be
  // counted in the attempt's jump counter or the global jump statistic.
  void incrementJumps() {
    if (!g_softToggle && (g_extrapolating || isFakePlayer(this))) {
      return;
    }
    PlayerObject::incrementJumps();
  }

  void update(float dt) override {
    if (g_softToggle) {
      PlayerObject::update(dt);
      return;
    }

    auto gameLayer = this->m_gameLayer;
    MyBGL *myGL = nullptr;
    if (gameLayer && geode::cast::typeinfo_cast<PlayLayer *>(gameLayer)) {
      myGL = static_cast<MyBGL *>(gameLayer);
    }

    if (isFakePlayer(this)) {
      PlayerObject::update(dt);
      this->m_isDead = false;
      return;
    }

    PlayerState *state = nullptr;
    if (myGL) {
      bool isP1 = (this == gameLayer->m_player1);
      state = &(isP1 ? myGL->m_fields->p1 : myGL->m_fields->p2);
    }

    CCPoint posBefore = this->getPosition();
    float rotBefore = this->getRotation();
    CCPoint velBefore = CCPoint(static_cast<float>(this->getCurrentXVelocity()),
                                static_cast<float>(this->m_yVelocity));

    if (state) {
      if (state->steps == 0) {
        state->prevTime = state->lastTime;
        state->lastPos = posBefore;
        state->prevVel = velBefore;
        state->lastRot = rotBefore;
        state->lastDt = 0;
      }
      state->prevStepRot = state->stepRot;
      state->prevStepDt = state->stepDt;
      state->stepRot = rotBefore;
      state->stepDt = dt;
      // the previous physics step is complete here: compare it with what
      // the prediction drew for it (reads only)
      checkPrediction(this, *state);
      state->noteSlope(this);
      if (this->m_isPlatformer) {
        judgePlatformer(this, *state);
      }
      // Click Between Frames splits a step at a click: the step count no
      // longer lines up with the predictions made before it
      if (std::fabs(dt - 0.25f) > 1e-4f) {
        state->inputEpoch++;
      }
    }

    PlayerObject::update(dt);

    if (state) {
      state->realSteps++;
      state->simulated += dt / 60.0;
      state->lastTime = getCurrentTimestamp();
      state->lastVel = CCPoint(static_cast<float>(this->getCurrentXVelocity()),
                               static_cast<float>(this->m_yVelocity));
      state->lastDt += dt;
      state->steps++;
    }
  }

  void spiderTestJumpInternal(bool dynamic) {
    if (g_softToggle) {
      PlayerObject::spiderTestJumpInternal(dynamic);
      return;
    }
    if (isFakePlayer(this)) {
      double yBefore = this->getPositionY();
      PlayerObject::spiderTestJumpInternal(dynamic);
      double yAfter = this->getPositionY();
      auto gameLayer = this->m_gameLayer;
      MyBGL *myGL = nullptr;
      if (gameLayer && geode::cast::typeinfo_cast<PlayLayer *>(gameLayer)) {
        myGL = static_cast<MyBGL *>(gameLayer);
      }
      if (myGL) {
        myGL->m_fields->m_teleportYOffset += (yAfter - yBefore);
      }
    } else {
      PlayerObject::spiderTestJumpInternal(dynamic);
    }
  }
};

class $modify(MyPlayLayer, PlayLayer) {
  static void onModify(auto &self) {
    (void)self.setHookPriority("PlayLayer::init", Priority::VeryEarly);
    (void)self.setHookPriorityPre("PlayLayer::destroyPlayer",
                                  Priority::First - 100);
    (void)self.setHookPriority("PlayLayer::resetLevel", Priority::VeryEarly);
    (void)self.setHookPriority("PlayLayer::resetLevelFromStart",
                               Priority::VeryEarly);
    (void)self.setHookPriority("PlayLayer::delayedResetLevel",
                               Priority::VeryEarly);
    (void)self.setHookPriority("PlayLayer::fullReset", Priority::VeryEarly);
    // only for the cost check: not hooked at all without its file
    if (!hasPredictionCheckFile()) {
      if (auto hook = self.getHook("PlayLayer::updateVisibility")) {
        hook.unwrap()->setAutoEnable(false);
      }
    }
  }

  void updateVisibility(float dt) override {
    double begin = g_predictionCheck ? getCurrentTimestamp() : 0.0;
    PlayLayer::updateVisibility(dt);
    if (g_predictionCheck) {
      g_costCheck.visibility += getCurrentTimestamp() - begin;
    }
  }

  // 2.2091 dropped the `useReplay` parameter of PlayLayer::init
  bool init(GJGameLevel *level, bool dontCreateObjects) {
    if (!PlayLayer::init(level, dontCreateObjects))
      return false;

#ifdef GEODE_IS_WINDOWS
    refreshCbfInputBinds(); // keybinds can change between levels
#endif

    return true;
  }

  void resetExtrapolation() {
    if (g_predictionCheck) {
      g_leadCheck.reset();
    }
    g_checkStats.report("attempt ended");
    g_cameraCheck.report();
    g_objectCheck.report();
    g_timingCheck.report();
    g_costCheck.report();
    auto myGL = static_cast<MyBGL *>(static_cast<GJBaseGameLayer *>(this));
    if (myGL) {
      myGL->restartPrediction();
    }
  }

  // turns the artwork over at the end of a mirror portal's transition; the
  // extrapolated camera must never do that
  void flipArt(bool flip) override {
    if (g_extrapolating && !g_softToggle) {
      return;
    }
    PlayLayer::flipArt(flip);
  }

  void destroyPlayer(PlayerObject *player, GameObject *object) override {
    if (g_softToggle) {
      PlayLayer::destroyPlayer(player, object);
      return;
    }
    auto myGL = static_cast<MyBGL *>(static_cast<GJBaseGameLayer *>(this));
    if (myGL) {
      // a fake player never dies; the drawn prediction only notes the hit
      if (player == myGL->m_fields->m_fakePlayer1 ||
          player == myGL->m_fields->m_fakePlayer2) {
        if (g_extrapolating) {
          myGL->m_fields->m_fakeHitHazard = true;
        }
        return;
      }
    }
    PlayLayer::destroyPlayer(player, object);
  }

  void resetLevel() override {
    PlayLayer::resetLevel();
    if (!g_softToggle) {
      resetExtrapolation();
    }
  }

  void loadFromCheckpoint(CheckpointObject *object) {
    PlayLayer::loadFromCheckpoint(object);
    if (!g_softToggle) {
      resetExtrapolation();
    }
  }

  void resetLevelFromStart() {
    PlayLayer::resetLevelFromStart();
    if (!g_softToggle) {
      resetExtrapolation();
    }
  }

  void delayedResetLevel() {
    PlayLayer::delayedResetLevel();
    if (!g_softToggle) {
      resetExtrapolation();
    }
  }

  void fullReset() {
    PlayLayer::fullReset();
    if (!g_softToggle) {
      resetExtrapolation();
    }
  }
};

class $modify(MyRingObject, RingObject) {
  void spawnCircle() {
    if (g_softToggle) {
      RingObject::spawnCircle();
      return;
    }
    if (g_extrapolating) {
      return;
    }
    RingObject::spawnCircle();
  }
};

class $modify(MyEnhancedGameObject, EnhancedGameObject) {
  void activatedByPlayer(PlayerObject *player) {
    if (g_softToggle) {
      EnhancedGameObject::activatedByPlayer(player);
      return;
    }
    if (isFakePlayer(player)) {
      phys::activateForTrajectory(reinterpret_cast<EffectGameObject *>(this),
                                  player);
    } else {
      EnhancedGameObject::activatedByPlayer(player);
    }
  }
};

class $modify(MyGJGroundLayer, GJGroundLayer) {
  void fadeInGround(float duration) {
    if (g_extrapolating) {
      return;
    }
    GJGroundLayer::fadeInGround(duration);
  }

  void fadeOutGround(float duration) {
    if (g_extrapolating) {
      return;
    }
    GJGroundLayer::fadeOutGround(duration);
  }
};
