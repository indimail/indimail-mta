/*
 * $Id: svc.c,v 1.18 2026-12-08 10:13:58+05:30 Cprogrammer Exp mbhangui $
 */
#include <unistd.h>
#include <fcntl.h>
#include "alloc.h"
#include "str.h"
#include "sig.h"
#include "ndelay.h"
#include "strerr.h"
#include "error.h"
#include "open.h"
#include "substdio.h"
#include "subfd.h"
#include "byte.h"
#include "sig.h"
#include "lock.h"
#include "scan.h"
#ifdef USE_RUNFS
#include "run_init.h"
#endif

#define FATAL   "svc: fatal: "
#define WARN    "svc: warning: "
#define OPTIONS "udropchUaitkxq12GwWsT"

unsigned int    datalen = 0, timeout = 0;
char            data[20], bspace[1];
int             fdorigdir;
substdio        b;

void
sigalrm(int i)
{
	(void) i;
	return;
}

int
doit(char **ptr, int *ret, int dlen, int opt)
{
	int             fd, i;
	char           *dir;

	while ((dir = *ptr++)) {
		fd = -1;
		if (chdir(dir) == -1) {
			strerr_warn4(WARN, "unable to chdir to directory ", dir, ": ", &strerr_sys);
			continue;
		}
#ifdef USE_RUNFS
		if ((fd = open_write("supervise/control")) == -1) {
			if (errno == error_nodevice) {
				strerr_warn4(WARN, "unable to control ", dir, ": supervise not running: ", 0);
				if (!*ret)
					*ret = 2;
				continue;
			}
			if (errno != error_noent) {
				strerr_warn4(WARN, "unable to open ", dir, "/supervise/control: ", &strerr_sys);
				if (!*ret)
					*ret = 1;
				continue;
			}
			switch ((i = run_init(dir)))
			{
			case 0: /*- cwd changed to /run/svscan/service_name */
				break;
			case 1: /*- /run, /var/run doesn't exist */
				strerr_warn4(WARN, "unable to control ", dir, ": supervise not running: ", 0);
				if (!*ret)
					*ret = 2;
				continue;
			case -1:
				strerr_die2sys(111, FATAL, "unable to get current working directory: ");
				break;
			case -2:
				strerr_warn4(WARN, "No run state information for ", dir, ": ", &strerr_sys);
				continue;
			case -3:
				strerr_warn3(WARN, dir, ": name too long", 0);
				continue;
			}
			if (i) {
				if (fchdir(fdorigdir) == -1)
					strerr_die2sys(111, FATAL, "unable to revert to original directory: ");
				continue;
			}
		}
#endif
		if (dlen) {
			if (fd == -1 && (fd = open_write("supervise/control")) == -1) {
				if (errno == error_nodevice || errno == error_noent) {
					strerr_warn4(WARN, "unable to control ", dir, ": supervise not running: ", 0);
					if (!*ret)
						*ret = 2;
				} else {
					if (!*ret)
						*ret = 1;
					strerr_warn4(WARN, "unable to control ", dir, ": ", &strerr_sys);
				}
			} else {
				ndelay_off(fd);
				substdio_fdbuf(&b, (ssize_t (*)(int,  char *, size_t)) write, fd, bspace, sizeof bspace);
				if (substdio_putflush(&b, data, dlen) == -1)
					strerr_warn4(WARN, "error writing commands to ", dir, ": ", &strerr_sys);
				close(fd);
			}
		} else
		if (opt == 'w' || opt == 'W') {
			if (substdio_put(subfderr, "waiting for ", 12) == -1 ||
					substdio_puts(subfderr, dir) == -1 ||
					substdio_put(subfderr, " to be ", 7) == -1)
				strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
			if (opt == 'w') {
				if (substdio_put(subfderr, "up ... ", 7) == -1)
					strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
			} else {
				if (substdio_put(subfderr, "down ... ", 9) == -1)
					strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
			}
			if (substdio_flush(subfderr) == -1)
				strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
			alarm(timeout);
			/*- open should block if service is down/up */
			fd = open(opt == 'w' ? "supervise/up" : "supervise/dn", O_WRONLY, 0);
			alarm(0);
			if (fd == -1) {
				if (errno == error_nodevice || errno == error_noent) {
					strerr_warn4(WARN, "unable to wait for ", dir, ": ", &strerr_sys);
					sleep(1);
				} else
				if (errno == error_intr) {
					if (!*ret)
						*ret = 3;
					if (substdio_put(subfderr, "timed out\n", 10) == -1 ||
							substdio_flush(subfderr) == -1)
						strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
				} else {
					if (substdio_put(subfderr, "failed\n", 7) == -1 ||
							substdio_flush(subfderr) == -1)
						strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
					strerr_warn4(WARN, "unable to wait for ", dir, ": ", &strerr_sys);
				}
			} else { /*- service is up/down */
				if (substdio_put(subfderr, "ok\n", 3) == -1 ||
						substdio_flush(subfderr) == -1)
					strerr_warn2(WARN, "error writing to descriptor 2: ", &strerr_sys);
				close(fd);
			}
		} /*- if (opt == 'w' || opt == 'W') */
		if (fchdir(fdorigdir) == -1)
			strerr_die2sys(111, FATAL, "unable to revert to original directory: ");
	} /* while ((dir = *argv++)) */
	return *ret;
}

/*-
 * A "batch" is a set of options together with the run of service
 * directories that follows it. Options accumulate until the first
 * non-option argument is seen. The non-option arguments that follow are
 * the services to which those options apply. An option seen after
 * service directories starts a new batch.
 *
 * svc -d a b       -> batch 1: down  a b
 * svc -d a -u b    -> batch 1: down  a    batch 2: up b
 */
typedef struct
{
	char            data[sizeof data];
	unsigned int    datalen;
	unsigned int    timeout;
	double          delay;
	int             sopt;
	int             first;  /*- index in argv of first service dir */
	int             count;  /*- number of service dirs */
} batch_t;

static void
usage(void)
{
	strerr_die1x(100,
		 "svc options: u up, d down, r restart, o once, x exit, p pause, c continue h hup\n"
		 "             a alarm, i interrupt, t term, k kill, q quit, U|1 SIGUSR1, 2 SIGUSR2\n"
		 "             G process group, w wait for up, W wait for down, T timeout, s sleep");
}

int
main(int argc, char **argv)
{
	int             i, j, k, nb = 0, exit_stat = 0, in_dirs = 0, no_more_opts = 0, opt;
	char           *s;
	batch_t        *bt, cur;

	if (!(bt = (batch_t *) alloc((size_t) (argc + 1) * sizeof(batch_t))))
		strerr_die2sys(111, FATAL, "out of memory: ");
	byte_zero((char *) &cur, sizeof cur);
	sig_ignore(sig_pipe);
	/*-
	 * Parse the whole command line first, so that a usage error is
	 * reported before any service has been touched.
	 */
	for (i = 1; i < argc; i++) {
		s = argv[i];
		if (!no_more_opts && s[0] == '-' && s[1]) {
			if (s[1] == '-' && !s[2]) { /*- "--": everything after is a service dir */
				no_more_opts = 1;
				for (j = i; j < argc; j++)
					argv[j] = argv[j + 1];
				argc--;
				i--;
				continue;
			}
			if (in_dirs) { /*- option after service dirs starts a new batch */
				bt[nb++] = cur;
				byte_zero((char *) &cur, sizeof cur);
				in_dirs = 0;
			}
			for (j = 1; (opt = (unsigned char) s[j]); j++) {
				k = str_chr(OPTIONS, opt);
				if (!OPTIONS[k])
					usage();
				if (opt == 'T') {
					if (s[j + 1])
						scan_uint(s + j + 1, &cur.timeout);
					else
					if (i + 1 < argc)
						scan_uint(argv[++i], &cur.timeout);
					else
						usage();
					break;
				}
				if (opt == 's') {
					if (s[j + 1])
						scan_double(s + j + 1, &cur.delay);
					else
					if (i + 1 < argc)
						scan_double(argv[++i], &cur.delay);
					else
						usage();
					if (cur.delay < 0.0)
						strerr_die2x(100, WARN, "delay cannot be negative");
					break;
				}
				if (opt == 'w' || opt == 'W') {
					cur.sopt = opt;
				} else /*- acculumate options in cur.data and increment datalen */
				if (cur.datalen < sizeof cur.data && byte_chr(cur.data, cur.datalen, opt) == cur.datalen)
					cur.data[cur.datalen++] = opt;
			} /*- for (j = 1; (opt = (unsigned char) s[j]); j++) */
			continue;
		} /*- if (!no_more_opts && s[0] == '-' && s[1]) */
		/*- non-option argument: a service directory */
		if (!in_dirs) {
			in_dirs = 1;
			cur.first = i; /* for an option, first service with the option */
			cur.count = 0;
		}
		cur.count++; /*- for an option, count of services with the same option */
	} /*- for (i = 1; i < argc; i++) */
	if (in_dirs) /*- last service should be associated with the last option */
		bt[nb++] = cur;
	sig_alarmcatch(sigalrm);
	if ((fdorigdir = open_read(".")) == -1)
		strerr_die2sys(111, FATAL, "unable to open current directory: ");
	for (i = j = 0; i < nb; i++) { /*- we re-use j for return status */
		/*-
		 * dirs of a batch are contiguous in argv. Terminate the list
		 * in place; the parse above is complete, so argv can be modified.
		 */
		argv[bt[i].first + bt[i].count] = 0;
		datalen = bt[i].datalen;
		timeout = bt[i].timeout;
		byte_copy(data, sizeof data, bt[i].data);
		if (datalen) {
			doit(argv + bt[i].first, &j, datalen, bt[i].sopt);
			if (j && !exit_stat)
				exit_stat = j;
			if (bt[i].delay)
				sleep(bt[i].delay);
		}
		if (bt[i].sopt) {
			doit(argv + bt[i].first, &j, 0, bt[i].sopt);
			if (j && !exit_stat)
				exit_stat = j;
		}
	}
	_exit(exit_stat);
}

void
getversion_svc_c(void)
{
	const char     *x = "$Id: svc.c,v 1.18 2026-12-08 10:13:58+05:30 Cprogrammer Exp mbhangui $";

	(void) x;
}

/*
 * $Log: svc.c,v $
 * Revision 1.18  2026-12-08 10:13:58+05:30  Cprogrammer
 * handle mixed option arguments for services specified on command line
 *
 * Revision 1.17  2026-11-10 22:00:09+05:30  Cprogrammer
 * fix compiler warning
 *
 * Revision 1.16  2026-11-10 16:12:27+05:30  mbhangui
 * fix set but unused variable warnings
 *
 * Revision 1.15  2026-07-07 22:19:45+05:30  Cprogrammer
 * fixed incorrect assignment of errno due to typo
 *
 * Revision 1.14  2026-06-05 09:22:36+05:30  Cprogrammer
 * fix compiler warning for unused rcs variable
 *
 * Revision 1.13  2025-01-21 23:35:34+05:30  Cprogrammer
 * Fixes for gcc14
 *
 * Revision 1.12  2024-10-24 18:08:54+05:30  Cprogrammer
 * added -w option to wait for service to be up
 * added -W option to wait for service to be down
 * added -T timeout option for -w, -W options
 *
 * Revision 1.11  2024-05-09 22:39:36+05:30  mbhangui
 * fix discarded-qualifier compiler warnings
 *
 * Revision 1.10  2023-03-04 14:42:52+05:30  Cprogrammer
 * check for supervise/ok in original service dir before run filesystem
 *
 * Revision 1.9  2020-11-30 23:19:48+05:30  Cprogrammer
 * change warning text message for missing directory in /run
 *
 * Revision 1.8  2020-11-30 22:53:40+05:30  Cprogrammer
 * continue instead of exit on run_init() failure
 *
 * Revision 1.7  2020-10-08 18:34:02+05:30  Cprogrammer
 * use /run, /var/run if system supports it
 *
 * Revision 1.6  2020-08-29 08:41:22+05:30  Cprogrammer
 * new option 'G' to send signal to entire process group
 *
 * Revision 1.5  2020-06-10 17:37:42+05:30  Cprogrammer
 * new option restart (stop and restart) a service
 *
 * Revision 1.4  2008-06-07 19:11:45+05:30  Cprogrammer
 * added sigquit, sigusr1, sigusr2 signals
 *
 * Revision 1.3  2004-10-22 20:31:16+05:30  Cprogrammer
 * added RCS id
 *
 * Revision 1.2  2004-10-12 00:09:01+05:30  Cprogrammer
 * replaced buffer functions with substdio
 *
 * Revision 1.1  2003-12-31 18:37:19+05:30  Cprogrammer
 * Initial revision
 *
 */
