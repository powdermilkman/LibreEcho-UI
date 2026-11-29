/*
 * The service-control environment boundary: shared by every process that runs
 * another service's init script (see service_env.c for why this exists).
 */
#ifndef LE_SERVICE_ENV_H
#define LE_SERVICE_ENV_H

#include <signal.h>

/*
 * Drop the calling service's own identity (ARGS, DAEMON, PIDFILE, LOGFILE)
 * from this process's environment. It is called in the forked child right
 * before exec so the child init script resolves its own defaults and its own
 * root-owned /etc/default file, and never the caller's command line.
 */
void le_service_env_isolate(void);

/*
 * Run `path` with `argv` (argv[0] is the process name, the array is
 * NULL-terminated) under that boundary, and wait for it. Returns 0 when the
 * child exited 0, and -1 when it could not be started, could not be waited
 * for, or exited non-zero. There is no bound: the caller decides how long a
 * service operation may take. Use le_service_command_timeout where a value has
 * to be bounded.
 */
int le_service_command(const char *path, const char *const *argv);

/*
 * The same command with an overall deadline. The child leads its own process
 * group, and when the deadline passes the group is SIGTERMed, then SIGKILLed,
 * and reaped before this returns, so the work the init script started cannot
 * outlive the call. Returns -1 for a command that timed out.
 */
int le_service_command_timeout(const char *path, const char *const *argv,
                               unsigned int timeout_ms);

/*
 * A monotonic millisecond clock shared with callers that track their own
 * deadlines, so a timeout is not measured with a second, differently-drifted
 * clock. Returns 0 when the clock is unavailable.
 */
long long le_service_monotonic_ms(void);

/*
 * Terminate the process group led by `pgid` the way a cancelled command is
 * terminated: SIGTERM, a grace period for the group to have no runnable member,
 * then SIGKILL what is left. The leader is not reaped here because the caller
 * owns that waitpid; a leader that has finished reads as dead already (see
 * le_service_group_is_live). This waits up to about two seconds, so it is for
 * a worker process (le_service_command_timeout); an event loop such as the web
 * daemon's must step through le_service_group_signal instead.
 */
void le_service_group_terminate(pid_t pgid);

/*
 * Send `sig` to the process group led by `pgid`, and to `pgid` itself in case
 * the group was never created. Never waits.
 */
void le_service_group_signal(pid_t pgid, int sig);

/*
 * The same command, for a caller that can be asked to stop while the child is
 * still running. `running` is the caller's own still-running flag -- the one
 * its signal handler clears, like the watchdog's -- and it is read before the
 * fork and while the child runs: when it is clear the child, and the process
 * group it leads, so the work it has started goes with it, is terminated,
 * reaped, and the call reports failure. Without this a stop request neither
 * ends a wait that retries across the signal nor ends the child: for the
 * watchdog that leaves a recovery reparented and still starting the service
 * its caller has just confirmed stopped. Pass NULL for a caller with no stop
 * request. See service_env.c for why the wait polls.
 */
int le_service_command_cancellable(const char *path, const char *const *argv,
                                   const volatile sig_atomic_t *running);

/*
 * Whether any member of process group `pgid` is still able to run. A process
 * that has finished and has not been reaped -- the zombie a killed recovery's
 * descendants become once their shell is gone -- is still a member of the
 * group, so kill(-pgid, 0) reports such a group as alive and a stop that
 * trusts that answer waits out a grace period for work that is already over.
 * See service_env.c.
 */
int le_service_group_is_live(pid_t pgid);

#endif
