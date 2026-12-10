/*
 * $Id: svscan-rc.c,v 1.2 2026-12-10 23:14:02+05:30 Cprogrammer Exp mbhangui $
 *
 * rc - minimal SysV runlevel script runner
 *
 * Usage: rc [runlevel]
 *
 * Runlevel:  argv[1], else $RUNLEVEL, else "3".
 * Previous:  $PREVLEVEL if set, else read from the state file, else "N".
 * Timeout:   $TIMEOUT seconds per script (default 60, 0 = no timeout).
 *
 * Runs <RCDIR>/rc<level>.d/ (Debian semantics):
 *   K??name -> "stop"  only if rc<prev>.d has S??name (it was running)
 *   S??name -> "start" only if rc<prev>.d has no S??name (not already running)
 *
 * The state file records "<level> <pid1 starttime>". If PID 1 has been
 * restarted since (e.g. container restart), the old level is ignored
 * and PREVLEVEL is treated as N.
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <substdio.h>
#include <subfd.h>
#include <buffer.h>
#include <strerr.h>
#include <qprintf.h>
#include <env.h>
#include <open.h>
#include <getln.h>
#include <subscanf.h>

#ifndef RCDIR
#define RCDIR "/etc"
#endif
#ifndef RCSTATE
#define RCSTATE "/run/rc.runlevel"
#endif
#define DEFAULT_LEVEL "3"
#define DEFAULT_TIMEOUT 60
#define KILL_GRACE 5
#define FATAL "svscan-rc: fatal: "
#define WARN  "svscan-rc: warn: "

static int      timeout_secs = DEFAULT_TIMEOUT;
static int      selfpipe[2];

static void
on_sigchld(int sig)
{
	int saved = errno;
	char c = 0;
	(void)sig;
	(void)!write(selfpipe[1], &c, 1);   /* non-blocking; a full pipe is fine */
	errno = saved;
}

static int
cmp(const struct dirent **a, const struct dirent **b)
{
	return strcmp((*a)->d_name, (*b)->d_name);
}

static int
select_ks(const struct dirent *e)
{
	const char     *n = e->d_name;
	return (n[0] == 'K' || n[0] == 'S') && isdigit((unsigned char) n[1]) && isdigit((unsigned char) n[2]) && n[3] != '\0';
}

static int
valid_level(const char *s, int allow_n)
{
	return s && strlen(s) == 1 && strchr(allow_n ? "0123456789SsN" : "0123456789Ss", s[0]);
}

/*
 * Start time of PID 1 (field 22 of /proc/1/stat); 0 if unavailable. 
 */
static unsigned long long
pid1_start(void)
{
	char           *p;
	static stralloc line = {0};
	substdio        ssin;
	char            inbuf[BUFFER_SMALL];
	int             fd, i, match;

	if ((fd = open_read("/proc/1/stat")) == -1)
		return 0;
	substdio_fdbuf(&ssin, (ssize_t (*)(int,  char *, size_t)) read, fd, inbuf, sizeof (inbuf));
	if (getln(&ssin, &line, &match, '\n') == -1) {
		close(fd);
		return 0;
	}
	close(fd);
	if (!line.len)
		return 0;
	if (match) {
		line.len--;
		line.s[line.len] = 0;
	} else
	if (!stralloc_0(&line))
		strerr_die2x(111, FATAL, "out of memory");
    p = strrchr(line.s, ')'); /* comm may contain spaces/parens */
    if (!p)
		return 0;
    p++;
	for (i = 3; i < 22; i++) {	/* skip fields 3..21 */
		while (*p == ' ')
			p++;
		while (*p && *p != ' ')
			p++;
	}
	return strtoull(p, NULL, 10);
}

static void
read_state(char *out)
{
	int             fd;
	char            lv;
	char            inbuf[BUFFER_SMALL];
	substdio        ssin;
	unsigned long long st;
	const char     *path = env_get("RCSTATE");

	*out = 'N';
	if (!path || !*path)
		path = RCSTATE;
	if ((fd = open_read(path)) == -1)
		return;
	substdio_fdbuf(&ssin, (ssize_t (*)(int,  char *, size_t)) read, fd, inbuf, sizeof (inbuf));
	if (subscanf(&ssin, " %c %llu", &lv, &st) == 2 && valid_level((char[]) { lv, 0 }, 0) && st == pid1_start())
		*out = lv;
	close(fd);
}

static void
write_state(const char *level)
{
	int             fd;
	const char     *path = env_get("RCSTATE");
	char            data[BUFFER_SMALL];
	substdio        ssout;

	if (!path || !*path)
		path = RCSTATE;
	if ((fd = open(path, O_CREAT|O_WRONLY, 0644)) == -1)
		strerr_die4sys(111, FATAL, "unable to open ", path, ": ");
	substdio_fdbuf(&ssout, (ssize_t (*)(int,  char *, size_t)) write, fd, data, sizeof data);
	if (subprintf(&ssout, "%s %llu\n", level, pid1_start()) == -1 ||
			substdio_flush(&ssout) == -1)
		strerr_die4sys(111, FATAL, "unable to write to ", path, ": ");
	close(fd);
}

/*
 * secs <= 0: wait forever. Returns 0 exited, -1 timed out, -2 error. 
 */
static int
wait_for(pid_t pid, int secs, int *status)
{
	struct timespec now;
	struct timeval  tv, *tvp;
	fd_set          rfds;
	char            buf[64];
	time_t          end = 0;
	pid_t           r;

	if (secs > 0) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		end = now.tv_sec + secs;
	}
	for (;;) {
		r = waitpid(pid, status, WNOHANG);
		if (r == pid)
			return 0;
		if (r < 0 && errno != EINTR)
			return -2;

		tvp = NULL;
		if (secs > 0) {
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (now.tv_sec >= end)
				return -1;
			tv.tv_sec = end - now.tv_sec;
			tv.tv_usec = 0;
			tvp = &tv;
		}
		/*-
		 * If the child exits after the waitpid above, the handler has
		 * already written to the pipe, so select returns immediately. 
		 */
		FD_ZERO(&rfds);
		FD_SET(selfpipe[0], &rfds);
		if (select(selfpipe[0] + 1, &rfds, NULL, NULL, tvp) > 0)
			while (read(selfpipe[0], buf, sizeof buf) > 0);	/* drain */
	}
}

static void
run(const char *path, const char *action)
{
	pid_t           pid;
	int             status, r;

	if (subprintf(subfderr, "rc: %s %s\n", path, action) == -1 ||
			substdio_flush(subfderr) == -1)
		strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
	pid = fork();
	if (pid < 0)
		strerr_die2sys(111, FATAL, "unable to create child: ");
	if (pid == 0) {
		if (setpgid(0, 0) == -1) /*- own group, so we can kill it all */
			strerr_die2sys(111, FATAL, "unable to set process group in child: ");
		execl(path, path, action, (char *) NULL);
		strerr_die4sys(127, FATAL, "unable to exec ", path, ": ");
	}
	if (setpgid(pid, pid) == -1) /*- avoid race with child */
		strerr_die2sys(111, FATAL, "unable to set process group: ");

	r = wait_for(pid, timeout_secs, &status);
	if (r == -1) {
		if (subprintf(subfderr, "rc: %s %s timed out after %ds, sending SIGTERM\n", path, action, timeout_secs) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
		kill(-pid, SIGTERM);
		if (wait_for(pid, KILL_GRACE, &status) == -1) {
			if (subprintf(subfderr, "rc: %s still running, sending SIGKILL\n", path) == -1 ||
					substdio_flush(subfderr) == -1)
				strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
			kill(-pid, SIGKILL);
			wait_for(pid, 0, &status);
		}
	} else
	if (r == -2) {
		if (subprintf(subfderr, "rc: waitpid: %s\n", strerror(errno)) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
	} else
	if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
		if (subprintf(subfderr, "rc: %s %s exited with %d\n", path, action, WEXITSTATUS(status)) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
	} else
	if (WIFSIGNALED(status)) {
		if (subprintf(subfderr, "rc: %s %s killed by signal %d\n", path, action, WTERMSIG(status)) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
	}
}

static int
has_start(struct dirent **l, int n, const char *name)
{
	int             i;
	for (i = 0; i < n; i++)
		if (l[i]->d_name[0] == 'S' && strcmp(l[i]->d_name + 3, name) == 0)
			return 1;
	return 0;
}

static void
run_set(const char *dir, struct dirent **cur, int n, struct dirent **prev, int pn, char prefix)
{
	static stralloc path = {0};
	const char     *name;
	int             i, was_running;

	for (i = 0; i < n; i++) {
		if (cur[i]->d_name[0] != prefix)
			continue;
		name = cur[i]->d_name + 3;
		was_running = has_start(prev, pn, name);

		if (prefix == 'K' && !was_running)
			continue;			/* nothing to stop */
		if (prefix == 'S' && was_running) {
			if (subprintf(subfderr, "rc: %s already running in previous level, skipping\n", name) == -1 ||
					substdio_flush(subfderr) == -1)
				strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
			continue;
		}
		if (qsprintf(&path, "%s/%s", dir, cur[i]->d_name) == -1) {
			strerr_die2x(111, WARN, "out of memory");
			continue;
		}
		if (access(path.s, X_OK) != 0) {
			if (subprintf(subfderr, "rc: skipping %s (not executable)\n", path.s) == -1 ||
					substdio_flush(subfderr) == -1)
				strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
			continue;
		}
		run(path.s, prefix == 'K' ? "stop" : "start");
	}
}

int
main(int argc, char **argv)
{
	const char     *level, *base, *t;
	static stralloc dir = {0}, pdir = {0};
	char            prev[2];
	struct dirent **cur = NULL, **pl = NULL;
	struct sigaction sa;
	int             n, pn = 0, i;

	level = argc > 1 ? argv[1] : env_get("RUNLEVEL");
	if (!level || !*level)
		level = DEFAULT_LEVEL;
	if (!valid_level(level, 0)) {
		if (subprintf(subfderr, "rc: invalid runlevel '%s'\n", level) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
		return 2;
	}

	t = env_get("PREVLEVEL");
	if (t && *t) {
		if (!valid_level(t, 1)) {
			if (subprintf(subfderr, "rc: invalid PREVLEVEL '%s'\n", t) == -1 ||
					substdio_flush(subfderr) == -1)
				strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
			return 2;
		}
		prev[0] = t[0];
	} else
		read_state(prev);
	prev[1] = '\0';

	t = env_get("TIMEOUT");
	if (t && *t) {
		char           *end;
		long            v = strtol(t, &end, 10);
		if (*end == '\0' && v >= 0 && v < 86400)
			timeout_secs = (int) v;
		else {
			if (subprintf(subfderr, "rc: invalid TIMEOUT '%s', using %d\n", t, timeout_secs) == -1 ||
					substdio_flush(subfderr) == -1)
				strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
		}
	}

	base = env_get("RCDIR");
	if (!base || !*base)
		base = RCDIR;

	if (!env_put2("RUNLEVEL", level))
		strerr_die2x(111, FATAL, "out of memory");
	if (!env_put2("PREVLEVEL", prev))
		strerr_die2x(111, FATAL, "out of memory");

	if (pipe(selfpipe) < 0) {
		if (subprintf(subfderr, "rc: pipe: %s\n", strerror(errno)) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
		return 1;
	}
	for (i = 0; i < 2; i++) {
		fcntl(selfpipe[i], F_SETFL, fcntl(selfpipe[i], F_GETFL) | O_NONBLOCK);
		fcntl(selfpipe[i], F_SETFD, FD_CLOEXEC);   /* don't leak into scripts */
	}
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_sigchld;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGCHLD, &sa, NULL);

	if (qsprintf(&dir, "%s/rc%s.d", base, level) == -1)
		strerr_die2x(111, FATAL, "out of memory");
	n = scandir(dir.s, &cur, select_ks, cmp);
	if (n < 0) {
		if (subprintf(subfderr, "rc: cannot read %s: %s\n", dir.s, strerror(errno)) == -1 ||
				substdio_flush(subfderr) == -1)
			strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
		return 1;
	}

	if (prev[0] != 'N') {
		if (qsprintf(&pdir, "%s/rc%s.d", base, prev) == -1)
			strerr_die2x(111, FATAL, "out of memory");
		pn = scandir(pdir.s, &pl, select_ks, cmp);
		if (pn < 0)
			pn = 0; /*- missing previous dir: nothing was running */
	}

	if (subprintf(subfderr, "rc: runlevel %s -> %s (timeout %ds)\n", prev, level, timeout_secs) == -1 ||
			substdio_flush(subfderr) == -1)
		strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");

	run_set(dir.s, cur, n, pl, pn, 'K');
	run_set(dir.s, cur, n, pl, pn, 'S');

	write_state(level);

	for (i = 0; i < n; i++)
		free(cur[i]);
	free(cur);
	for (i = 0; i < pn; i++)
		free(pl[i]);
	free(pl);
	if (subprintf(subfderr, "rc: runlevel %s done\n", level) == -1 ||
			substdio_flush(subfderr) == -1)
		strerr_die2sys(111, FATAL, "unable to write to descriptor 2: ");
	return 0;
}

/*
 * $Log: svscan-rc.c,v $
 * Revision 1.2  2026-12-10 23:14:02+05:30  Cprogrammer
 * fix for OSX
 *
 * Revision 1.1  2026-12-10 22:51:55+05:30  Cprogrammer
 * Initial revision
 *
 */
