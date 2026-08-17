/* sil_probe.r — resources for the SiI3512 probe app (mirrors the proven nkdump). */
#include "Processes.r"
#include "Types.r"

resource 'SIZE' (-1) {
    reserved, acceptSuspendResumeEvents, reserved, canBackground,
    multiFinderAware, backgroundAndForeground, dontGetFrontClicks,
    ignoreChildDiedEvents, is32BitCompatible, isHighLevelEventAware,
    onlyLocalHLEvents, notStationeryAware, dontUseTextEditServices,
    notDisplayManagerAware, reserved, reserved,
    800 * 1024, 600 * 1024
};

resource 'vers' (1, "SiI3512Probe") {
    0x85, 0x00, development, 0x85, verUS,
    "85.0", "85.0 SiI3512 CONTEXT DISCRIMINATOR: 12 spaced reads in the safe scan context + FM re-entrancy counter"
};
