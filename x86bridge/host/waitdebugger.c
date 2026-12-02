// libx86bridge_waitdebugger.dylib: run_native.py --lldb inserts it first so the game
// holds still before main() until lldb has attached (X86B_WAIT_DEBUGGER=<seconds>).
//
// run_native.py attaches lldb to a game it started instead of letting lldb launch it:
// debugserver starts a launched process as its own "responsible" process, so macOS checks
// the game binary itself for access to an external volume (TCC Removable Volumes). Every
// rebuild of the ad hoc signed game is a new identity, so that check denied the inserted
// libraries ("file system sandbox blocked open()") or put a permission prompt on screen.
// A game started normally inherits the terminal app's access.
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int traced(void)
{
	struct kinfo_proc info;
	size_t size = sizeof(info);
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
	if (sysctl(mib, 4, &info, &size, NULL, 0) != 0)
		return 0;
	return (info.kp_proc.p_flag & P_TRACED) != 0;
}

__attribute__((constructor)) static void wait_for_debugger(void)
{
	const char *value = getenv("X86B_WAIT_DEBUGGER");
	if (!value)
		return;
	int seconds = atoi(value);
	unsetenv("X86B_WAIT_DEBUGGER"); // not for processes the game starts
	if (seconds <= 0)
		seconds = 60;
	for (int i = 0; i < seconds * 200 && !traced(); i++)
		usleep(5000);
	fprintf(stderr, "x86bridge_waitdebugger: %s\n", traced() ? "debugger attached" : "no debugger, going on");
}
