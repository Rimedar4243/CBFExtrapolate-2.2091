#pragma once

#include <Geode/Geode.hpp>

extern bool g_cbfSoftToggle;

void earlyInputSetup();

// Click Between Frames (a separate mod) is loaded and not soft-toggled off.
// Always false on macOS and iOS, where the prediction does not use its
// timestamps.
bool cbfActive();

bool collectEarlyClicks(std::vector<PlayerButtonCommand> &out, double &target,
                        double lastTime, double sampleSeconds,
                        double stepSeconds, bool player2Block,
                        bool isTwoPlayer);

#ifdef GEODE_IS_WINDOWS

void refreshCbfInputBinds();
#endif
