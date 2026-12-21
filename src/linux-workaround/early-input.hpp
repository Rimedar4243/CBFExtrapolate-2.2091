#pragma once

#include <Geode/Geode.hpp>

extern bool g_cbfSoftToggle;

void earlyInputSetup();

// Click Between Frames (a separate mod, available on all five platforms) is
// loaded and not soft-toggled off.
bool cbfActive();

bool collectEarlyClicks(std::vector<PlayerButtonCommand> &out, double &target,
                        double lastTime, double sampleSeconds,
                        double stepSeconds, bool player2Block,
                        bool isTwoPlayer);

#ifdef GEODE_IS_WINDOWS

void refreshCbfInputBinds();
#endif
