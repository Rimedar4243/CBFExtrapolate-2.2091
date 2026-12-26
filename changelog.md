# 2.6.0
- New setting: Toggle Key, a key that turns the mod off and on while playing (F8 unless you change it)
- Platformer levels: the icon is now predicted with a simulated copy of the player, like in all other levels, so jumps, landings and walls are drawn ahead exactly. The mod compares it with the simpler way of 2.5.9 all the time and draws the one that is closer, for example on moving platforms. Only the drawing moves
- Lighter on slow devices: when drawing many moving objects ahead takes too much of each frame, only the ones that move with the player or the camera still are. It turns itself on and off
- When the camera follows an object instead of the player, it is now drawn ahead together with the icon, so the icon no longer jitters there
- Slopes that move along with the player: the icon is no longer drawn too low while it stays at the same height on them

# 2.5.9
- New setting: Extrapolation Amount, a slider for how far ahead the game is drawn. 100% is the automatic amount used so far
- Camera extrapolation fixed: when the camera follows the icon up or down it now moves ahead together with it. Before, only the icon did, so it ran ahead of the camera and the level stuttered vertically, more so on screens with a lower refresh rate
- The predicted camera is now stepped the same way the game does it, which keeps it exact at lower refresh rates
- Objects moved by triggers are now drawn ahead together with the camera. Before, objects that travel with the player stayed behind and jittered on screen
- Objects moved or turned by rotate, follow and scale triggers are drawn ahead too, and so is the size of the ones that grow or shrink, so they no longer move in uneven steps next to the rest of the level
- Platformer levels are extrapolated too: the icon, the camera and moving objects are drawn ahead, and the icon stops at walls, floors, ceilings, slopes and turned blocks. Only the drawing moves
- The end of a slope and the edge of a block are predicted correctly: the icon is no longer drawn too low for a moment where the game sets it on the block
- Teleport triggers are no longer predicted: the icon could be drawn far away for a moment where the game did not teleport it. Teleport portals and orbs still are
- Moving objects keep the right lead while the level runs in slow motion
- Spider orbs: the icon is no longer drawn too high right after the teleport
- Jump pads that reverse direction are now part of the prediction
- Mirror portals: the extrapolation keeps running while the level turns over. Before, it was switched off for the whole transition, so the icon, the camera and the level fell back to the physics steps
- Size portals: the icon is drawn in its new size as soon as the predicted path passes the portal, together with its position, and a rolling ball goes on at the speed of its new size
- Speed portals: the prediction uses the new speed right after the portal is touched, not one physics step later, together with the jump strength and gravity that belong to it. In dual mode both icons change speed together
- Gravity and game mode portals: in dual mode a gravity change of one icon is now part of the prediction of the other one too, also when it comes from an orb, a pad or a click, and an icon that follows the other one into its game mode gets the right gravity. Gravity portals that are used up are no longer predicted
- Teleport portals: the drawn camera now follows a predicted teleport the way the game's camera does, a teleport is no longer undone in the prediction when a wall is touched in the same step, and portals that turn a dash are predicted
- Teleport portals that redirect or set the speed: the prediction now leaves the portal in the right direction and respects its speed limits
- Linux (Wine / Proton): the early click display works with the current version of Click Between Frames again
- Unused code removed
- Extrapolation keeps its full lead in every game mode: a prediction that runs into a wall or a hazard is no longer cut short. It cannot know the next click, so fast and mini waves in tight spaces lost most of their lead, and on screens with a lower refresh rate (phones above all) nearly all of it. The icon can be drawn inside a hazard for a moment right before a death, as before 2.5.7
- Smoother motion at 60 and 120 Hz: uneven frame timing is now recognised as display timing at these rates and smoothed out. On phones and tablets this starts right away, at every refresh rate
- The drawn wave trail turns where the predicted path turns instead of cutting the corner
- Icon trail fixed: once the trail lets go of the icon (after landing or a mode change), what is left of it fades out in place again instead of moving with the drawn icon

# 2.5.8
- D block extrapolation updated: a wave touching a D block is now extrapolated vertically too, and its drawn height is held only while it really slides along a surface
- The wave trail, the icon trail (every game mode) and the ship / UFO / swing fire now end at the drawn icon instead of at the real player a little behind it. Only their drawing moves; it is put back after the draw

# 2.5.7
- After the draw, the layers the camera moves (object layer, background, ground, middleground and their sprites) are put back by calling only the setters whose value actually changed. Before, every setter ran on every node every frame, which marks each node, and for batched sprites their whole subtree, for recalculation and re-uploads sprite colours even when nothing moved
- Less work per frame, which keeps frame times even at high refresh rates: the copy of the game state the draw restores from is kept and refilled instead of built from scratch every frame, and the camera tween filter no longer builds a new map every frame
- A prediction that runs into a hazard stops where GD will kill the player, so the icon is no longer drawn inside the spike for a frame before the death; it also stops spinning there
- The drawn lead is capped at 0.125 s (enough for a steady 20 fps), and before the frame pacer has measured the display the assumed interval is capped at 1/30 s, so a stutter can no longer throw the icon and the camera far ahead for one frame

# 2.5.6
- macOS and iOS are built again (on Intel macOS runners), so this release is for all five platforms: Windows, macOS, Android32, Android64 and iOS
- No code changes since 2.5.5: on macOS and iOS this brings the 2.5.5 changes listed below

# 2.5.5
- This release is built for Windows, Android32 and Android64 only; macOS and iOS stay on 2.5.4 for now
- Input latency on Windows, Android32 and Android64; only the drawn prediction is changed
  - Without Click Between Frames, a click waiting in GD's queue is drawn where GD will apply it: in its physics step with Click Between Steps on, at the start of the next update otherwise. Before, such clicks could be left out of the prediction until physics caught up
  - Click and touch timestamps on another clock than the mod's are mapped through GD's platform clock, with or without Click Between Frames, or taken as just made when that is not possible, so a click is never dropped from the prediction because of its clock
  - A press and a release at the same moment keep their order in the prediction
- Dash orbs and the icon rotation started by an orb are now predicted on every platform, not only on Windows
- Less work per frame, which matters most at high refresh rates: the draw reuses its buffers instead of allocating them every frame, no longer rebuilds a set of every ground node, and skips a duplicate copy of the game state

# 2.5.4
- Smooth frame pacing and icon rotation extrapolation are now always on; their two settings were removed. "Soft Toggle" still turns the whole mod off
- The update notice in the main menu and its one-click install are back, with the "Check for Updates" setting. The notice shows the installed and the new version, such as "v2.5.4 -> v2.5.5"

# 2.5.3
- Removed the update notice and one-click install added in 2.5.2, with its setting; the mod no longer contacts GitHub. New versions are installed by hand
- The GitHub link on the mod page now opens this fork

# 2.5.2
- Update notice in the main menu: when a newer release of this fork is on GitHub, one click on Update downloads, verifies and installs it; a restart makes it active
  - The file is only installed if its checksum, mod id, version, GD version and platform all match; otherwise the current version is kept
  - Checked once per game start, never during a level; can be turned off in the settings
  - iOS opens the download page instead
- More accurate prediction (only the invisible fake player is changed)
  - The fake player now starts every prediction from the complete movement state of the real one; about 100 more fields are copied, where leftovers of an older prediction could be used before (jump buffering, boosts, slopes, robot jump, per-level physics switches)
  - Speed portals are predicted, including the wave's slope
  - An orb that is only touched is no longer treated as used, so a click later in the same prediction can still use it

# 2.5.1
- Icon rotation is now extrapolated in every game mode: cube, ball, wave, robot and spider join ship, UFO and swing
  - Uses the last two physics steps: a rotation that is settling slows down with the icon instead of overshooting, a reversal is corrected on the next step, and a cube on flat ground is never drawn past the next quarter turn
  - Sudden angle jumps, such as a wave flipping direction, are not predicted
  - Dashing and platformer mode are still left alone

# 2.5.0
- Ported to Geometry Dash 2.2091 and Geode SDK 6.1.0
  - `PlayLayer::init` hook follows the new `(level, dontCreateObjects)` signature
  - `gd::vector` / `gd::unordered_map` replaced by `std::` containers (Geode 6 dropped gnustl)
  - Member fields renamed in the 2.2091 bindings updated (PlayerObject, GameObject, GJGameState)
  - GJGameState snapshot uses the bindings' copy operations, with the field list as a fallback
  - Mod state listener moved to `$on_game(Loaded)` (Geode 6 event API)
  - Removed unused hard-coded 2.2081 function offsets
  - Calls without an iOS address in the 2.2091 bindings are skipped on iOS
- New frame pacer: the extrapolation clock is locked to the display's refresh interval with a double-precision sub-step accumulator, removing the rhythmic judder at refresh rates that do not divide 240 (144/165/280/300/360/540 Hz...)
  - Tuned for 60-540 Hz: fixed refresh rates are detected and tracked on a timeline PLL, so timestamp noise is never mistaken for a missed refresh, even at 480-540 Hz
  - VRR / changing frame caps are followed without a lasting offset between drawn and game time
  - Truly irregular frame timing (uncapped, no vsync) is detected and falls back to the original formula
- Early-click placement uses a long-term time scale instead of the per-frame one that swung with the 1/2-step rhythm
- Camera extrapolation:
  - The camera is only moved ahead when the players it follows were (both of them in dual mode), so the icon no longer jumps back and forth on screen when a player's extrapolation is skipped
  - An extrapolated camera move that is non-finite or far larger than the drawn players' move is dropped for that frame instead of flashing for one frame
- Icon rotation is now extrapolated for ship, UFO and swing (visual only, can be turned off)
- New settings: "Smooth Frame Pacing" and "Rotation Extrapolation"
- Visual-only hardening (the extrapolated draw can no longer leave anything behind in the real game):
  - The whole game state, the layer's shared collision buffers and the camera box are restored after the fake players' pass and again after the draw, whether or not the camera was extrapolated
  - Predicted teleports no longer write to the real portal object, no longer create empty groups in the level and no longer consume the game's random sequence (a random multi-portal destination is simply not predicted)
  - A fake player's jump is no longer counted in the attempt's jump counter or the jump statistic
  - Events, group spawns/toggles, pickups, item edits and object destruction are blocked while the visual pass runs
  - The icon's two rotation axes are saved and restored separately

# 2.4.0
- PR #14 by @notregoshi:
  - fix: resolve micro stutter at non-240-divisor refresh rates (90/100/144/165Hz) by sampling unsimulated remainder instead of CPU time
  - feat(linux): read CBF SHM in fake player for early input fetching to fix inconsistent input delay
- Extrapolation now predicts up to the time the frame is shown instead of only one physics step (fixes no visible extrapolation at low FPS)
- Fixed duplicate player icons appearing with the mod enabled
- Fixed player 2 inputs being ignored by the Wine CBF workaround
- Fixed build on non-Windows platforms

# 2.3.6
- Fixed some levels not working correctly

# 2.3.4
- Removed shared memory reading
- Various bug fixes

# 2.3.3
- Keybind support for Linux

# 2.3.2
- Fixed D-block issue (again)

# 2.3.1
- Fixed D-block issue

# 2.3.0
- wine workaround

# 2.2.13
- Fixed a bug where the ground (or parts of it) would occasionally disappear or fade out permanently during gameplay. (probably; I can't test this because this bug is very rare)

# 2.2.12
- Fixed a bug where objects remained visually flipped (X-flipped) in place after exiting a mirror portal.
- Improved rendering stability and fixed potential visual glitches.

# 2.2.11
- Fixed player model jittering or falling through flat blocks.
- Fixed wall-climbing and corner clipping bugs.
- Fixed game lag and memory leaks (wave trails/particles accumulating) when dying or restarting.
- Added support for the game's native Click Between Steps (CBS) input setting during frame extrapolation.
- Fixed extrapolation state not resetting properly when loading from checkpoints in practice mode.
- Fixed fake player freezing in narrow corridors (such as D-block slides) and during attempts due to desynchronized position/lastPosition variables and un-cleared collision log dictionaries.

# 2.2.10
- Fixed a bug where the screen would shake infinitely upon actual player death by restoring the `!dead` (checking only `m_isDead` flag) checks to the extrapolation triggers.

# 2.2.9
- Fixed a game crash (Access Violation / DEP violation at 0x0) occurring during `MyBGL::visit` when trying to restore positions of ground child nodes that were deleted during standard visit traversal by implementing an active-tree validation check.

# 2.2.8
- Fixed a bug where crashing under Noclip (especially in Wave mode) would permanently disable extrapolation for the rest of the attempt.
- implemented explicit copying of special block states (D-blocks, J-blocks, H-blocks, force blocks) and dash attributes during player state synchronization to natively support Wave sliding and other gameplay elements.

# 2.2.7
- Expanded camera trigger extrapolation to include Static Camera, Camera Zoom, Camera Target, Gameplay Offset, and auxiliary target follow triggers.
- Fully restored all modified camera states in SafeGameState to prevent state pollution.
- Fixed a game freeze bug caused by division-by-near-zero in Player 1's extrapolation timeScale calculation.
- Fixed player interpolation stutter/freeze under Noclip mode when clipping inside solid blocks or passing through walls.
- Bypassed player simulation halts at wall impacts by enabling `ignoreDamage` natively during extrapolation.

# 2.2.6
- Fixed physics-affecting camera tween bugs that caused object misalignments.
- Fixed temporary blur/shader effect glitches occurring on restarting attempts.
- Fixed practice mode and startpos input buffering/hold click bugs by preserving queued inputs across attempts.

# 2.2.5
- Fixed game crashes occurring when resetting levels, players dying, or changing Startpos.

# 2.2.4
- Added extrapolation for camera offset and zoom triggers and etc.

# 2.2.3
- Fixed stuck input (autojump/remains pressed) bugs when resetting/restarting levels.
- Disabled player rotation extrapolation entirely to prevent bugs.

# 2.2.2
- Optimized and cleaned up internal extrapolation code.

# 2.2.1
- Fixed mirror portal issue (probably).
- Fixed player stuttering/jittering under low game speed warp settings (e.g. 0.25x).

# 2.2.0
- Fixed camera trigger overshooting by calling actual game's updateCamera function and restoring state in physics tick.
- Fixed player overshooting when player hits speed portals.

# 2.1.1
- Fixed a crash on level reset by reusing fake player objects instead of recreating them.

# 2.1.0
- Fixed ground layer position offset issue during camera y-axis interpolation.
- Fixed memory leak of fake players causing FPS drops over time.

# 2.0.11
- Added camera zoom extrapolation
- Modified soft toggle to disable all hooks

# 2.0.10
- Disabled visual extrapolation in Platformer mode.

# 2.0.9
- Added cheat tags because it could be considered a cheat on leaderboards or forums.

# 2.0.8
- changed fake player's parent to 'this'
- blocked extrapolation in editor

# 2.0.7
- Fixed the issue where the object activation state was determined by the fake player.

# 2.0.6
- added simulation for orbs, gravity portals, etc.

# 2.0.5
- fixed an issue where P2 was simulated when not in Dual Mode
- fixed an issue in MegaHack where fakeplayer was judged to be dead and hitboxes were displayed (probably)

# 2.0.3
- Support cross-platform
- Better rotation extrapolation

# 2.0.2
- Solved the problem where simulations affected actual physics.
- Fixed the issue where fake player death triggered MegaHack's death detector.

# 2.0.1
- Changed to use Silicate's physics simulation logic (to avoid affecting actual game physics)

# 2.0.0
- Refactored to mimic actual game physics (Most accurate frame extrapolation ever)

# 1.0.6
- Added soft-toggle setting

# 1.0.5
- Various optimizations

# 1.0.4
- Fixed the issue where getSettingValue was being called unnecessarily many times.

# 1.0.2
- optimized

# 1.0.0
- Initial release
