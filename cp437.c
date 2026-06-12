/* cp437 - Emulate a CP437 (IBMPC) character set terminal.  Works best on a UTF-8 terminal.
 *
 * Usage: cp437 [-u] <command> [args...]
 *
 * Kevin Easton, June 2011.
 * Released under the 3-clause BSD license - see COPYRIGHT file for details.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <assert.h>
#include <locale.h>
#include <unistd.h>
#include <signal.h>
#if defined(__FreeBSD__)
 #include <libutil.h>
#elif defined (__OpenBSD__) || defined (__NetBSD__) || defined (__APPLE__)
 #include <util.h>
#else
 #include <pty.h>
#endif
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <iconv.h>

struct conv {
	iconv_t cd;
	size_t bytesleft;
	char buf[4096];
};

/* copy_converted()
 *
 * Copies bytes from one file descriptor to another, passing them through iconv() on the way.
 * 'conv' stores the conversion state, including any unconverted partial multibyte sequences.
 */
ssize_t copy_converted(int to_fd, int from_fd, struct conv *conv)
{
	ssize_t nbytes;
	char *inptr = conv->buf;
	int retry;

	nbytes = read(from_fd, conv->buf + conv->bytesleft, sizeof conv->buf - conv->bytesleft);
	if (nbytes < 1)
		return nbytes;
	conv->bytesleft += nbytes;

	do {
		char buf[4096];
		char *outptr = buf;
		size_t outbytesleft = sizeof buf;

		retry = 0;
		if (iconv(conv->cd, &inptr, &conv->bytesleft, &outptr, &outbytesleft) == (size_t)-1) {
			if (errno == EILSEQ) {
				assert(conv->bytesleft > 0);
				inptr++;
				conv->bytesleft--;
				retry = 1;
			} else if (errno == E2BIG) {
				retry = 1;
			}
		}
	
		if (outptr > buf)	
			write(to_fd, buf, outptr - buf);
	} while (retry);

	if (conv->bytesleft > 0)
		memmove(conv->buf, inptr, conv->bytesleft);

	return nbytes;
}

/* copy_raw()
 *
 * Copies bytes from one file descriptor to another unchanged.
 */
ssize_t copy_raw(int to_fd, int from_fd)
{
	char buf[4096];
	ssize_t nbytes;

	nbytes = read(from_fd, buf, sizeof buf);
	if (nbytes > 0)
		write(to_fd, buf, nbytes);
	return nbytes;
}

/* utf8_seq()
 *
 * Checks for a UTF-8 sequence at the start of 'p' (with 'n' bytes available).
 * Returns the sequence length (1-4) if valid, 0 if invalid, or -1 if the
 * available bytes are a valid prefix of a sequence that needs more bytes.
 * Overlong encodings, surrogates and values above U+10FFFF are rejected.
 */
static int utf8_seq(const unsigned char *p, size_t n)
{
	unsigned char c = p[0];
	unsigned char lo = 0x80, hi = 0xBF;
	int len, i;

	if (c < 0x80)
		return 1;
	else if (c < 0xC2)
		return 0;
	else if (c < 0xE0)
		len = 2;
	else if (c < 0xF0) {
		len = 3;
		if (c == 0xE0) lo = 0xA0;
		if (c == 0xED) hi = 0x9F;
	} else if (c < 0xF5) {
		len = 4;
		if (c == 0xF0) lo = 0x90;
		if (c == 0xF4) hi = 0x8F;
	} else
		return 0;

	for (i = 1; i < len; i++) {
		if ((size_t)i >= n)
			return -1;
		if (i == 1) {
			if (p[i] < lo || p[i] > hi)
				return 0;
		} else {
			if (p[i] < 0x80 || p[i] > 0xBF)
				return 0;
		}
	}
	return len;
}

/* conv_write()
 *
 * Converts 'len' bytes at 'ptr' through 'cd' and writes them to 'to_fd'.
 */
static void conv_write(int to_fd, iconv_t cd, char *ptr, size_t len)
{
	while (len > 0) {
		char outbuf[8192];
		char *outptr = outbuf;
		size_t outbytesleft = sizeof outbuf;

		if (iconv(cd, &ptr, &len, &outptr, &outbytesleft) == (size_t)-1) {
			if (errno == EILSEQ) {
				ptr++;
				len--;
			} else if (errno != E2BIG) {
				len = 0;
			}
		}
		if (outptr > outbuf)
			write(to_fd, outbuf, outptr - outbuf);
	}
}

/* copy_output_utf8()
 *
 * Copies child output to the terminal for the -u (UTF-8 passthrough) mode.
 * ASCII is written unchanged.  Each maximal run of high bytes (>= 0x80) is
 * validated as UTF-8: runs that are valid UTF-8 in their entirety are passed
 * through unchanged (text from UTF-8 sources, e.g. emoji and accented
 * characters on IRC), while invalid runs are converted from CP437 (line
 * drawing and ANSI art).  CP437 art almost always appears in runs of several
 * high bytes that do not form valid UTF-8, so the ambiguity is rarely hit in
 * practice.  An incomplete UTF-8 sequence at the end of the buffer is carried
 * over to the next read.
 */
ssize_t copy_output_utf8(int to_fd, int from_fd, struct conv *conv)
{
	ssize_t nbytes;
	unsigned char *buf = (unsigned char *)conv->buf;
	size_t total, pos = 0;

	nbytes = read(from_fd, conv->buf + conv->bytesleft, sizeof conv->buf - conv->bytesleft);
	if (nbytes < 1)
		return nbytes;
	total = conv->bytesleft + nbytes;
	conv->bytesleft = 0;

	while (pos < total) {
		size_t start = pos;
		size_t q, carry;
		int valid;

		if (buf[pos] < 0x80) {
			while (pos < total && buf[pos] < 0x80)
				pos++;
			write(to_fd, buf + start, pos - start);
			continue;
		}

		while (pos < total && buf[pos] >= 0x80)
			pos++;

		q = start;
		carry = 0;
		valid = 1;
		while (q < pos) {
			int len = utf8_seq(buf + q, pos - q);
			if (len > 0) {
				q += len;
			} else if (len < 0 && pos == total) {
				carry = pos - q;
				break;
			} else {
				valid = 0;
				break;
			}
		}

		if (valid) {
			if (q > start)
				write(to_fd, buf + start, q - start);
			if (carry > 0)
				memmove(conv->buf, buf + q, carry);
			conv->bytesleft = carry;
		} else {
			conv_write(to_fd, conv->cd, conv->buf + start, pos - start);
		}
	}

	return nbytes;
}

/* A pipe and a signal handlers to allow some signals to be handled by the main select() loop. */
int signal_pipe[2];

void sigwinch(int sig)
{
	write(signal_pipe[1], "W", 1);
}

void sigchld(int sig)
{
	write(signal_pipe[1], "C", 1);
}

int main(int argc, char *argv[])
{
	int master;
	int status;
	int nfds;
	int utf8_passthrough = 0;
	int argi = 1;
	pid_t childpid;
	struct termios term;
	struct termios term_orig;
	struct winsize win;
	struct conv to_child, from_child;
	struct sigaction sa;

	/* Set up the LC_CTYPE locale - the character set of the real terminal */
	setlocale(LC_CTYPE, "");

	if (argi < argc && strcmp(argv[argi], "-u") == 0) {
		utf8_passthrough = 1;
		argi++;
	}

	if (argi >= argc) {
		fprintf(stderr, "Usage: %s [-u] <command> [args...]\n"
		    "  -u  pass valid UTF-8 child output through unconverted, and pass\n"
		    "      terminal input through unconverted\n", argv[0]);
		return 2;
	}

	/* Obtain initial terminal parameters */
	if (tcgetattr(STDIN_FILENO, &term) != 0) {
		perror("tcgetattr");
		return 1;
	}
	if (ioctl(STDIN_FILENO, TIOCGWINSZ, &win) < 0) {
		perror("tty_ioctl(TIOCGWINSZ)");
		return 1;
	}

	/* Set up iconv conversion descriptors.  We use "" for the real terminal, to request the
	 * character set defined by the locale.  This isn't guaranteed by POSIX, but then _nothing_
	 * about iconv is guaranteed by POSIX.
	 */
	if (!utf8_passthrough) {
		if ((to_child.cd = iconv_open("CP437//TRANSLIT", "")) == (iconv_t)-1) {
			perror("iconv_open(CP437//TRANSLIT, \"\")");
			return 1;
		}
		to_child.bytesleft = 0;
	}
	if ((from_child.cd = iconv_open("//TRANSLIT", "CP437")) == (iconv_t)-1) {
		perror("iconv_open(//TRANSLIT, \"CP437\")");
		return 1;
	}
	from_child.bytesleft = 0;

	/* Create and execute the child process */
	childpid = forkpty(&master, NULL, &term, &win);

	switch(childpid)
	{
		case -1:
			perror("forkpty");
			return 1;

		case 0:
			/* Munge the locale for the child - probably not the best way to do this. */
			putenv("LANG=C");
			execvp(argv[argi], argv + argi);
			perror("exec");
			return 1;

		default:
			break;
	}

	/* Set the real tty into raw mode */
	term_orig = term;
	cfmakeraw(&term);
	tcsetattr(STDIN_FILENO, TCSANOW, &term);

	/* Establish signal handlers and pipe */
	pipe(signal_pipe);

	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;

	sa.sa_handler = &sigwinch;
	sigaction(SIGWINCH, &sa, NULL);

	sa.sa_handler = &sigchld;
	sigaction(SIGCHLD, &sa, NULL);

	if (signal_pipe[0] > master)
		nfds = signal_pipe[0] + 1;
	else
		nfds = master + 1;
	/* Main loop - we stop on any error or EOF */
	while (1) {
		ssize_t nbytes;
		fd_set readfds;
	
		FD_ZERO(&readfds);
		FD_SET(STDIN_FILENO, &readfds);
		FD_SET(master, &readfds);
		FD_SET(signal_pipe[0], &readfds);

		if (select(nfds, &readfds, NULL, NULL, NULL) < 0) {
			if (errno == EINTR)
				continue;
			else
				break;
		}

		if (FD_ISSET(STDIN_FILENO, &readfds)) {
			if (utf8_passthrough)
				nbytes = copy_raw(master, STDIN_FILENO);
			else
				nbytes = copy_converted(master, STDIN_FILENO, &to_child);
			if (nbytes < 1)
				break;
		}

		if (FD_ISSET(master, &readfds)) {
			if (utf8_passthrough)
				nbytes = copy_output_utf8(STDOUT_FILENO, master, &from_child);
			else
				nbytes = copy_converted(STDOUT_FILENO, master, &from_child);
			if (nbytes < 1)
				break;
		}

		if (FD_ISSET(signal_pipe[0], &readfds)) {
			char x;
			pid_t waited;
			
			read(signal_pipe[0], &x, 1);
			switch (x) {
				/* SIGWINCH: Our terminal has resized, so resize the pty */
				case 'W':
				ioctl(STDIN_FILENO, TIOCGWINSZ, &win);
				ioctl(master, TIOCSWINSZ, &win);
				break;

				/* SIGCHLD: Check for our child process stopping */
				case 'C':
				do {
					waited = waitpid(childpid, &status, WNOHANG | WUNTRACED);
				} while (waited < 0 && errno == EINTR);
			
				if (waited > 0 && WIFSTOPPED(status)) {
					/* Child has stopped, so we need to restore the original
					   terminal settings and then stop ourselves too. */
					tcsetattr(STDIN_FILENO, TCSANOW, &term_orig);
					raise(SIGSTOP);
					/* Once we've been restarted, restart our child process
					   and put the terminal back into raw mode. */
					kill(waited, SIGCONT);
					tcsetattr(STDIN_FILENO, TCSANOW, &term);
					ioctl(STDIN_FILENO, TIOCGWINSZ, &win);
					ioctl(master, TIOCSWINSZ, &win);
				}
				break;
			}
		}
	}
	
	/* Close the pty and wait for the child to exit */
	close(master);
	while (waitpid(childpid, &status, 0) < 0 && errno == EINTR)
		;

	/* Try to restore the original tty settings */
	tcsetattr(STDIN_FILENO, TCSANOW, &term_orig);
	tcsetattr(STDOUT_FILENO, TCSANOW, &term_orig);
	tcsetattr(STDERR_FILENO, TCSANOW, &term_orig);

	return WIFEXITED(status) ? WEXITSTATUS(status) : 127;
}
