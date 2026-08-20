/* sil_census.r -- resources for the SiI3512 live-census reader. */
#include "Processes.r"
#include "Types.r"

resource 'SIZE' (-1) {
    reserved, acceptSuspendResumeEvents, reserved, canBackground,
    multiFinderAware, backgroundAndForeground, dontGetFrontClicks,
    ignoreChildDiedEvents, is32BitCompatible, isHighLevelEventAware,
    onlyLocalHLEvents, notStationeryAware, dontUseTextEditServices,
    notDisplayManagerAware, reserved, reserved,
    400 * 1024, 300 * 1024
};

resource 'vers' (1, "SiI3512Census") {
    0x01, 0x00, development, 0x00, verUS,
    "153.c1", "153.c1 SiI3512: read the live production I/O census from Gestalt (read-only)"
};
