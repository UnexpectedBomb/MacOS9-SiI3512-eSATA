/* sil_flash_probe.r -- resources for the SiI3512 boot-flash probe.
 *
 * The partition is larger than the census app's because this one holds a 4 KB read buffer plus the
 * Name Registry property buffers, and because a 512 KB dump does thousands of FSWrite calls -- the
 * one thing that must never fail here is the write of the backup. */
#include "Processes.r"
#include "Types.r"

resource 'SIZE' (-1) {
    reserved, acceptSuspendResumeEvents, reserved, canBackground,
    multiFinderAware, backgroundAndForeground, dontGetFrontClicks,
    ignoreChildDiedEvents, is32BitCompatible, isHighLevelEventAware,
    onlyLocalHLEvents, notStationeryAware, dontUseTextEditServices,
    notDisplayManagerAware, reserved, reserved,
    600 * 1024, 500 * 1024
};

resource 'vers' (1, "SiI3512FlashProbe") {
    0x01, 0x00, development, 0x00, verUS,
    "f2", "f2 SiI3512: read the card's boot flash through BAR5+0x50 (READ ONLY, no write path)"
};
