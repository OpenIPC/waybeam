#ifndef VENC_RESPAWN_H
#define VENC_RESPAWN_H

/* Process-level respawn helper, shared between Star6E and Maruko
 * backends.  Maruko respawns on every reinit: its in-process teardown
 * can page-fault inside MI_SYS_IMPL_FlushInputPortTasks.  Star6E
 * respawns only for changes its in-process rebuild does not cover (see
 * "Reinit" in star6e_runtime.c), and as that rebuild's fallback.
 *
 * Pattern:
 *
 *   1. Runtime's reinit handler calls venc_respawn_request()
 *      and exits the run loop.
 *   2. main() invokes backend->teardown (clean MI_SYS_Exit).
 *   3. main() checks venc_respawn_pending() and, if set, calls
 *      venc_respawn_after_exit() which forks; the parent returns
 *      and main() exits, the child waits for the parent PID to
 *      actually die, then execv's /proc/self/exe.  Forking AFTER
 *      teardown is critical — if we forked before, the child
 *      would inherit MI device fds and the kernel's per-pid
 *      cleanup wouldn't fully fire when the parent calls
 *      MI_SYS_Exit.
 *
 * Bench-validated on Star6E against 12 consecutive cross-mode
 * sensor SIGHUPs with no degradation.  Originally lived in
 * star6e_runtime.c — lifted here so Maruko can use the same
 * machinery for ref_* preset deltas that the in-process reinit
 * cannot survive. */

/** Request a process-level respawn after current backend teardown
 *  completes.  Latched flag — call sites do not need to coordinate. */
void venc_respawn_request(void);

/** Returns non-zero iff venc_respawn_request() has been called
 *  since process start. */
int venc_respawn_pending(void);

/** Fork a child that waits for the parent to exit, then execv's
 *  /proc/self/exe.  Caller MUST exit the process immediately after
 *  this returns from the parent path (it is a non-blocking fork). */
void venc_respawn_after_exit(void);

#endif /* VENC_RESPAWN_H */
