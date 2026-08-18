/* Packaging for the app-less eSATA activator extension: the 68K INIT code resource (sil_init.flt)
 * plus the PowerPC activator fragment (SiI3512Activate.pef) as a 'PPC ' (128) resource.
 * The INIT does Get1Resource('PPC ',128) -> GetMemFragment -> FindSymbol("InstallMe") -> Mixed Mode;
 * InstallMe re-loads the same 'PPC ' resource and InstallDriverFromMemory's it as the resident copy.
 * See resident/sil_activate.c's header for why the resident copy must be DM-owned. */
#include "Retro68.r"

type 'INIT' {
	RETRO68_CODE_TYPE
};

resource 'INIT' (128, locked) {
	dontBreakAtEntry, $$read("sil_init.flt");
};

data 'PPC ' (128) {
	$$read("SiI3512Activate.pef")
};
