# Tickfix

Corrects **late** presses/releases in Geometry Dash (Geode, GD 2.2081, Windows + Android).

When you click, Tickfix tests (with a hidden ghost player) whether that click would
have survived 1, 2, 3 ... N ticks earlier (240 ticks = 1 second). If the click as given
would die but an earlier one survives, your player is moved to where the earlier click
would have put it and the click goes through.

Supported: cube, ship, wave (single player, non-platformer).
Not corrected (clicks pass through untouched): ball, ufo, robot, spider, swing, dual,
and any moment where an orb / pad / portal is near, because the ghost doesn't simulate them.
Moving objects and triggers are not rewound, only the player.

Settings: max rewind (default 150 ticks), check ahead (72), assumed cube hold (10), log.

Build: push to GitHub and run the "Build Tickfix" action; download `Build Output`
(contains `local.tickfix.geode`).

Ghost-player technique adapted from Afterflow by prsevend (MIT, see LICENSE).
This is a leveling aid, not for submitting records.
