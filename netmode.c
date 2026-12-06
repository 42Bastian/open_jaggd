/*
 * SPDX-License-Identifier: CC0-1.0
 *
 * Server/client mode for jaggd. See netmode.h for the protocol.
 */

/* Needed for getaddrinfo(), mkdtemp() & friends with glibc and -std=c99 */
#define _DEFAULT_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <poll.h>
#include <netdb.h>
#include <arpa/inet.h>

#include "netmode.h"

#define MAX_REQUEST_SIZE (64 * 1024)	/* JSON header line */
#define MAX_ARGS 64
#define MAX_FILES 8
#define MAX_FILE_SIZE 0xffffffffu	/* jaggd's limit, see PrepFile() */
#define MAX_NAME_LEN 255
#define OUTPUT_CHUNK 4096		/* Max output bytes per message */

/* ------------------------------------------------------------------------ */
/* Minimal JSON support                                                     */
/* ------------------------------------------------------------------------ */

typedef struct {
	const char *p;
	const char *end;
} JsonParser;

static void JsonSkipWs(JsonParser *jp)
{
	while ((jp->p < jp->end) &&
	       ((*jp->p == ' ') || (*jp->p == '\t') ||
		(*jp->p == '\r') || (*jp->p == '\n'))) {
		jp->p++;
	}
}

static bool JsonExpect(JsonParser *jp, char c)
{
	JsonSkipWs(jp);
	if ((jp->p < jp->end) && (*jp->p == c)) {
		jp->p++;
		return true;
	}
	return false;
}

static bool JsonHex4(JsonParser *jp, unsigned *out)
{
	unsigned v = 0;
	int i;

	if ((jp->end - jp->p) < 4) return false;

	for (i = 0; i < 4; i++) {
		char c = *jp->p++;
		v <<= 4;
		if ((c >= '0') && (c <= '9')) v |= c - '0';
		else if ((c >= 'a') && (c <= 'f')) v |= c - 'a' + 10;
		else if ((c >= 'A') && (c <= 'F')) v |= c - 'A' + 10;
		else return false;
	}

	*out = v;
	return true;
}

/* Parses a JSON string into a newly malloc'd, NUL-terminated UTF-8 string */
static char *JsonParseString(JsonParser *jp)
{
	char *out, *o;

	if (!JsonExpect(jp, '"')) return NULL;

	/* Decoded output is never longer than the encoded input */
	out = malloc((jp->end - jp->p) + 1);
	if (!out) return NULL;
	o = out;

	while (jp->p < jp->end) {
		unsigned char c = *jp->p++;

		if (c == '"') {
			*o = '\0';
			return out;
		}

		if (c < 0x20) break; /* Unescaped control character */

		if (c != '\\') {
			*o++ = c;
			continue;
		}

		if (jp->p >= jp->end) break;

		switch (*jp->p++) {
		case '"':  *o++ = '"';  break;
		case '\\': *o++ = '\\'; break;
		case '/':  *o++ = '/';  break;
		case 'b':  *o++ = '\b'; break;
		case 'f':  *o++ = '\f'; break;
		case 'n':  *o++ = '\n'; break;
		case 'r':  *o++ = '\r'; break;
		case 't':  *o++ = '\t'; break;
		case 'u': {
			unsigned cp, lo;

			if (!JsonHex4(jp, &cp)) goto fail;

			if ((cp >= 0xd800) && (cp < 0xdc00)) {
				/* High surrogate, low surrogate must follow */
				if (((jp->end - jp->p) < 2) ||
				    (jp->p[0] != '\\') || (jp->p[1] != 'u')) {
					goto fail;
				}
				jp->p += 2;
				if (!JsonHex4(jp, &lo) ||
				    (lo < 0xdc00) || (lo >= 0xe000)) {
					goto fail;
				}
				cp = 0x10000 + ((cp - 0xd800) << 10) +
					(lo - 0xdc00);
			} else if ((cp >= 0xdc00) && (cp < 0xe000)) {
				goto fail;
			}

			if (cp == 0) goto fail; /* No embedded NULs */

			if (cp < 0x80) {
				*o++ = cp;
			} else if (cp < 0x800) {
				*o++ = 0xc0 | (cp >> 6);
				*o++ = 0x80 | (cp & 0x3f);
			} else if (cp < 0x10000) {
				*o++ = 0xe0 | (cp >> 12);
				*o++ = 0x80 | ((cp >> 6) & 0x3f);
				*o++ = 0x80 | (cp & 0x3f);
			} else {
				*o++ = 0xf0 | (cp >> 18);
				*o++ = 0x80 | ((cp >> 12) & 0x3f);
				*o++ = 0x80 | ((cp >> 6) & 0x3f);
				*o++ = 0x80 | (cp & 0x3f);
			}
			break;
		}
		default:
			goto fail;
		}
	}

fail:
	free(out);
	return NULL;
}

/* Skips any JSON value (used for unknown keys) */
static bool JsonSkipValue(JsonParser *jp, int depth)
{
	char *s;

	if (depth > 16) return false;

	JsonSkipWs(jp);
	if (jp->p >= jp->end) return false;

	switch (*jp->p) {
	case '"':
		s = JsonParseString(jp);
		free(s);
		return s != NULL;

	case '[':
	case '{': {
		const bool isObj = (*jp->p == '{');
		const char close = isObj ? '}' : ']';

		jp->p++;
		if (JsonExpect(jp, close)) return true;

		do {
			if (isObj) {
				s = JsonParseString(jp);
				free(s);
				if (!s || !JsonExpect(jp, ':')) return false;
			}
			if (!JsonSkipValue(jp, depth + 1)) return false;
		} while (JsonExpect(jp, ','));

		return JsonExpect(jp, close);
	}

	default:
		/* Number, true, false, null */
		if (!strchr("-0123456789tfn", *jp->p)) return false;
		while ((jp->p < jp->end) &&
		       strchr("+-.0123456789eEtruefalsn", *jp->p)) {
			jp->p++;
		}
		return true;
	}
}

static bool JsonParseUint(JsonParser *jp, uint64_t max, uint64_t *out)
{
	uint64_t v = 0;
	bool any = false;

	JsonSkipWs(jp);

	while ((jp->p < jp->end) && (*jp->p >= '0') && (*jp->p <= '9')) {
		v = v * 10 + (*jp->p++ - '0');
		if (v > max) return false;
		any = true;
	}

	*out = v;
	return any;
}

/*
 * Appends len bytes of str JSON-encoded to buf. NUL bytes are dropped.
 * Returns false if it doesn't fit.
 */
static bool JsonAppendStringN(char *buf, size_t bufSize, size_t *pos,
			      const char *str, size_t len)
{
	const unsigned char *s = (const unsigned char *)str;
	const unsigned char *end = s + len;
	size_t p = *pos;

#define PUT(c) do { if (p + 1 >= bufSize) return false; buf[p++] = (c); } while (0)

	PUT('"');
	for (; s < end; s++) {
		switch (*s) {
		case '\0': break;
		case '"':  PUT('\\'); PUT('"');  break;
		case '\\': PUT('\\'); PUT('\\'); break;
		case '\n': PUT('\\'); PUT('n');  break;
		case '\r': PUT('\\'); PUT('r');  break;
		case '\t': PUT('\\'); PUT('t');  break;
		default:
			if (*s < 0x20) {
				static const char hex[] = "0123456789abcdef";
				PUT('\\'); PUT('u'); PUT('0'); PUT('0');
				PUT(hex[*s >> 4]); PUT(hex[*s & 0xf]);
			} else {
				PUT(*s);
			}
			break;
		}
	}
	PUT('"');
#undef PUT

	buf[p] = '\0';
	*pos = p;
	return true;
}

static bool JsonAppendString(char *buf, size_t bufSize, size_t *pos,
			     const char *str)
{
	return JsonAppendStringN(buf, bufSize, pos, str, strlen(str));
}

static bool JsonParseInt(JsonParser *jp, int *out)
{
	uint64_t v;
	bool neg;

	JsonSkipWs(jp);
	neg = (jp->p < jp->end) && (*jp->p == '-');
	if (neg) jp->p++;
	if (!JsonParseUint(jp, 0x7fffffff, &v)) return false;

	*out = neg ? -(int)v : (int)v;
	return true;
}

/* ------------------------------------------------------------------------ */
/* Request                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct {
	int arg;	/* Index into the "args" array */
	char *name;	/* Base name of the file */
	uint32_t size;	/* Number of payload bytes */
} RequestFile;

typedef struct {
	int argc;
	char *argv[MAX_ARGS + 2]; /* argv[0] = program name, NULL terminated */
	int nFiles;
	RequestFile files[MAX_FILES];
} Request;

static void FreeRequest(Request *req)
{
	int i;

	/* argv[0] is a static string */
	for (i = 1; i < req->argc; i++) {
		free(req->argv[i]);
	}
	for (i = 0; i < req->nFiles; i++) {
		free(req->files[i].name);
	}
	memset(req, 0, sizeof(*req));
}

static bool ParseFileEntry(JsonParser *jp, RequestFile *f)
{
	bool haveArg = false;
	bool haveSize = false;
	uint64_t v;

	if (!JsonExpect(jp, '{')) return false;

	do {
		char *key = JsonParseString(jp);
		bool ok;

		if (!key || !JsonExpect(jp, ':')) {
			free(key);
			return false;
		}

		if (!strcmp(key, "arg")) {
			ok = haveArg = JsonParseUint(jp, MAX_ARGS, &v);
			f->arg = (int)v;
		} else if (!strcmp(key, "size")) {
			ok = haveSize = JsonParseUint(jp, MAX_FILE_SIZE, &v);
			f->size = (uint32_t)v;
		} else if (!strcmp(key, "name")) {
			free(f->name);
			ok = (f->name = JsonParseString(jp)) != NULL;
		} else {
			ok = JsonSkipValue(jp, 0);
		}

		free(key);
		if (!ok) return false;
	} while (JsonExpect(jp, ','));

	return JsonExpect(jp, '}') && haveArg && haveSize && f->name;
}

/* A received file name must be a plain name: it's used as a path component */
static bool IsSafeFileName(const char *name)
{
	size_t len = strlen(name);

	return (len > 0) && (len <= MAX_NAME_LEN) &&
		!strchr(name, '/') && !strchr(name, '\\') &&
		strcmp(name, ".") && strcmp(name, "..");
}

static bool ValidateFiles(const Request *req)
{
	int i, j;

	for (i = 0; i < req->nFiles; i++) {
		const RequestFile *f = &req->files[i];
		size_t nameLen = strlen(f->name);
		const char *arg;

		if (!IsSafeFileName(f->name)) return false;
		if (f->arg + 1 >= req->argc) return false;

		/* The argument must be "name" or "name,suboptions" */
		arg = req->argv[f->arg + 1];
		if (strncmp(arg, f->name, nameLen) ||
		    ((arg[nameLen] != '\0') && (arg[nameLen] != ','))) {
			return false;
		}

		for (j = 0; j < i; j++) {
			if (req->files[j].arg == f->arg) return false;
		}
	}

	return true;
}

static bool ParseRequest(const char *json, size_t len, Request *req)
{
	JsonParser jp = { json, json + len };
	bool haveArgs = false;
	bool haveFiles = false;

	memset(req, 0, sizeof(*req));
	req->argv[0] = "jaggd";
	req->argc = 1;

	if (!JsonExpect(&jp, '{')) goto fail;

	if (JsonExpect(&jp, '}')) goto done;

	do {
		char *key = JsonParseString(&jp);

		if (!key || !JsonExpect(&jp, ':')) {
			free(key);
			goto fail;
		}

		if (!strcmp(key, "args")) {
			free(key);
			if (haveArgs || !JsonExpect(&jp, '[')) goto fail;
			haveArgs = true;

			if (JsonExpect(&jp, ']')) continue;

			do {
				char *arg;

				if (req->argc > MAX_ARGS) goto fail;
				if (!(arg = JsonParseString(&jp))) goto fail;
				req->argv[req->argc++] = arg;
			} while (JsonExpect(&jp, ','));

			if (!JsonExpect(&jp, ']')) goto fail;
		} else if (!strcmp(key, "files")) {
			free(key);
			if (haveFiles || !JsonExpect(&jp, '[')) goto fail;
			haveFiles = true;

			if (JsonExpect(&jp, ']')) continue;

			do {
				if (req->nFiles >= MAX_FILES) goto fail;
				if (!ParseFileEntry(&jp,
						&req->files[req->nFiles++])) {
					goto fail;
				}
			} while (JsonExpect(&jp, ','));

			if (!JsonExpect(&jp, ']')) goto fail;
		} else {
			free(key);
			if (!JsonSkipValue(&jp, 0)) goto fail;
		}
	} while (JsonExpect(&jp, ','));

	if (!JsonExpect(&jp, '}')) goto fail;

done:
	JsonSkipWs(&jp);
	if (jp.p != jp.end) goto fail;
	if (!haveArgs) goto fail;
	if (!ValidateFiles(req)) goto fail;

	req->argv[req->argc] = NULL;
	return true;

fail:
	FreeRequest(req);
	return false;
}

/* ------------------------------------------------------------------------ */
/* Socket helpers                                                           */
/* ------------------------------------------------------------------------ */

static bool SendAll(int fd, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = send(fd, buf, len, 0);

		if (n < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		buf += n;
		len -= n;
	}
	return true;
}

static bool WriteAll(int fd, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, buf, len);

		if (n < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		buf += n;
		len -= n;
	}
	return true;
}

/* Buffered connection: JSON lines, optionally followed by raw file data */
typedef struct {
	int fd;
	size_t len;	/* Bytes in buf */
	size_t pos;	/* Bytes of buf consumed */
	char buf[MAX_REQUEST_SIZE];
} Conn;

static void ConnInit(Conn *c, int fd)
{
	c->fd = fd;
	c->len = c->pos = 0;
}

/*
 * Reads the next line to the start of c->buf (NUL terminated, without the
 * newline). Returns its length, or -1 on error, overlong line, or EOF without
 * data. Data after the newline stays buffered.
 */
static ssize_t ConnReadLine(Conn *c)
{
	size_t scanned = 0;

	/* Drop the previous line */
	if (c->pos > 0) {
		memmove(c->buf, c->buf + c->pos, c->len - c->pos);
		c->len -= c->pos;
		c->pos = 0;
	}

	for (;;) {
		char *nl = memchr(c->buf + scanned, '\n', c->len - scanned);
		ssize_t n;

		if (nl) {
			*nl = '\0';
			c->pos = (nl - c->buf) + 1;
			return nl - c->buf;
		}
		scanned = c->len;

		if (c->len >= sizeof(c->buf) - 1) return -1; /* Too long */

		n = recv(c->fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len, 0);

		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}

		if (n == 0) {
			/* EOF without newline: accept what we have */
			if (c->len == 0) return -1;
			c->buf[c->len] = '\0';
			c->pos = c->len;
			return c->len;
		}

		c->len += n;
	}
}

/* Copies exactly size bytes from the connection to outFd */
static bool ConnCopyToFd(Conn *c, int outFd, uint32_t size)
{
	while (size > 0) {
		size_t chunk;

		if (c->pos >= c->len) {
			ssize_t n = recv(c->fd, c->buf, sizeof(c->buf), 0);

			if (n < 0) {
				if (errno == EINTR) continue;
				return false;
			}
			if (n == 0) return false; /* Premature EOF */

			c->pos = 0;
			c->len = n;
		}

		chunk = c->len - c->pos;
		if (chunk > size) chunk = size;

		if (!WriteAll(outFd, c->buf + c->pos, chunk)) return false;

		c->pos += chunk;
		size -= chunk;
	}

	return true;
}

static void PrintAddr(const struct sockaddr *sa, char *out, size_t outSize)
{
	char host[NI_MAXHOST], serv[NI_MAXSERV];
	socklen_t saLen = (sa->sa_family == AF_INET6) ?
		sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);

	if (getnameinfo(sa, saLen, host, sizeof(host), serv, sizeof(serv),
			NI_NUMERICHOST | NI_NUMERICSERV)) {
		snprintf(out, outSize, "?");
	} else if (sa->sa_family == AF_INET6) {
		snprintf(out, outSize, "[%s]:%s", host, serv);
	} else {
		snprintf(out, outSize, "%s:%s", host, serv);
	}
}

/* ------------------------------------------------------------------------ */
/* Server                                                                   */
/* ------------------------------------------------------------------------ */

static void RemoveTmpDir(const char *tmpDir, const Request *req)
{
	char path[4096];
	int i;

	if (!tmpDir[0]) return;

	for (i = 0; i < req->nFiles; i++) {
		snprintf(path, sizeof(path), "%s/%d/%s", tmpDir, i,
			 req->files[i].name);
		unlink(path);
		snprintf(path, sizeof(path), "%s/%d", tmpDir, i);
		rmdir(path);
	}

	rmdir(tmpDir);
}

/*
 * Stores the transferred files in a fresh private directory, as
 * <tmpDir>/<index>/<name>, and rewrites the corresponding arguments to point
 * there (relative to tmpDir, which the command will run in). Keeping the
 * original base name matters: jaggd uses it to detect the file type and as
 * the destination name on the SD card.
 */
static bool ReceiveFiles(Conn *c, Request *req, char *tmpDir,
			 size_t tmpDirSize, const char *peer)
{
	const char *base = getenv("TMPDIR");
	char path[4096];
	int i;

	if (!base || !base[0]) base = "/tmp";

	snprintf(tmpDir, tmpDirSize, "%s/jaggd.XXXXXX", base);
	if (!mkdtemp(tmpDir)) {
		fprintf(stderr, "[%s] Cannot create temp dir: %s\n", peer,
			strerror(errno));
		tmpDir[0] = '\0';
		return false;
	}

	for (i = 0; i < req->nFiles; i++) {
		const RequestFile *f = &req->files[i];
		char **arg = &req->argv[f->arg + 1];
		char *newArg;
		int fd;
		bool ok;

		snprintf(path, sizeof(path), "%s/%d", tmpDir, i);
		if (mkdir(path, 0700)) {
			fprintf(stderr, "[%s] mkdir '%s': %s\n", peer, path,
				strerror(errno));
			return false;
		}

		snprintf(path, sizeof(path), "%s/%d/%s", tmpDir, i, f->name);
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0) {
			fprintf(stderr, "[%s] open '%s': %s\n", peer, path,
				strerror(errno));
			return false;
		}

		printf("[%s] Receiving %s (%" PRIu32 " bytes)\n", peer,
		       f->name, f->size);

		ok = ConnCopyToFd(c, fd, f->size);
		if (close(fd)) ok = false;

		if (!ok) {
			fprintf(stderr, "[%s] Transfer of '%s' failed\n", peer,
				f->name);
			return false;
		}

		newArg = malloc(strlen(*arg) + 16);
		if (!newArg) return false;
		sprintf(newArg, "%d/%s", i, *arg);
		free(*arg);
		*arg = newArg;
	}

	return true;
}

/*
 * Sends one {"out":...} or {"err":...} message to the client. Clears
 * *clientOk if the client is gone, so the remaining output is only drained.
 */
static void SendOutput(int fd, bool *clientOk, const char *key,
		       const char *data, size_t len)
{
	/* Worst case every byte becomes \u00XX */
	static char msg[OUTPUT_CHUNK * 6 + 32];
	size_t pos;

	if (!*clientOk) return;

	pos = snprintf(msg, sizeof(msg), "{\"%s\":", key);
	if (!JsonAppendStringN(msg, sizeof(msg) - 3, &pos, data, len)) return;
	msg[pos++] = '}';
	msg[pos++] = '\n';

	if (!SendAll(fd, msg, pos)) *clientOk = false;
}

static int ExecuteRequest(Request *req, const char *workDir, NetCommandFn cmd,
			  int clientFd)
{
	int outPipe[2], errPipe[2];
	struct pollfd pfd[2];
	bool clientOk = true;
	char chunk[OUTPUT_CHUNK];
	char msg[64];
	pid_t pid;
	int status;
	int nOpen;
	int i;

	fflush(stdout);
	fflush(stderr);

	if (pipe(outPipe)) {
		perror("pipe");
		return -1;
	}
	if (pipe(errPipe)) {
		perror("pipe");
		close(outPipe[0]);
		close(outPipe[1]);
		return -1;
	}

	/*
	 * Run each command in a child process: jaggd aborts on USB errors and
	 * keeps all option state in locals, so this keeps the server alive and
	 * every command starts from a clean slate.
	 */
	pid = fork();

	if (pid < 0) {
		perror("fork");
		close(outPipe[0]); close(outPipe[1]);
		close(errPipe[0]); close(errPipe[1]);
		return -1;
	}

	if (pid == 0) {
		int code;

		/* Capture the command's output so it can go to the client */
		dup2(outPipe[1], STDOUT_FILENO);
		dup2(errPipe[1], STDERR_FILENO);
		close(outPipe[0]); close(outPipe[1]);
		close(errPipe[0]); close(errPipe[1]);
		close(clientFd);

		if (workDir && chdir(workDir)) {
			fprintf(stderr, "Cannot chdir to '%s': %s\n",
				workDir, strerror(errno));
			_exit(0xff);
		}

		code = cmd(req->argc, req->argv);
		fflush(stdout);
		fflush(stderr);
		_exit(code & 0xff);
	}

	close(outPipe[1]);
	close(errPipe[1]);

	/* Forward output to the client and echo it on the server console */
	pfd[0].fd = outPipe[0];
	pfd[1].fd = errPipe[0];
	pfd[0].events = pfd[1].events = POLLIN;
	nOpen = 2;

	while (nOpen > 0) {
		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR) continue;
			perror("poll");
			break;
		}

		for (i = 0; i < 2; i++) {
			ssize_t n;

			if ((pfd[i].fd < 0) || !pfd[i].revents) continue;

			n = read(pfd[i].fd, chunk, sizeof(chunk));

			if ((n < 0) && (errno == EINTR)) continue;

			if (n <= 0) {
				close(pfd[i].fd);
				pfd[i].fd = -1;	/* poll() ignores it */
				nOpen--;
				continue;
			}

			fwrite(chunk, 1, n, i ? stderr : stdout);
			fflush(i ? stderr : stdout);
			SendOutput(clientFd, &clientOk, i ? "err" : "out",
				   chunk, n);
		}
	}

	for (i = 0; i < 2; i++) {
		if (pfd[i].fd >= 0) close(pfd[i].fd);
	}

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			perror("waitpid");
			return -1;
		}
	}

	if (WIFEXITED(status)) {
		/* Map 255 back to -1 (jaggd's failure code) */
		return (signed char)WEXITSTATUS(status);
	}

	if (WIFSIGNALED(status)) {
		snprintf(msg, sizeof(msg),
			 "Command terminated by signal %d\n", WTERMSIG(status));
		fputs(msg, stderr);
		SendOutput(clientFd, &clientOk, "err", msg, strlen(msg));
	}

	return -1;
}

static void SendReply(int fd, int exitCode, const char *error)
{
	char reply[128];

	if (error) {
		snprintf(reply, sizeof(reply), "{\"exit\":%d,\"error\":\"%s\"}\n",
			 exitCode, error);
	} else {
		snprintf(reply, sizeof(reply), "{\"exit\":%d}\n", exitCode);
	}

	SendAll(fd, reply, strlen(reply));
}

static void HandleConnection(int fd, const struct sockaddr *peer,
			     NetCommandFn cmd)
{
	static Conn conn;
	char peerStr[NI_MAXHOST + NI_MAXSERV + 4];
	char tmpDir[4096] = "";
	struct timeval tv = { 30, 0 };
	Request req;
	ssize_t len;
	int exitCode;
	int i;

	PrintAddr(peer, peerStr, sizeof(peerStr));

	/* Don't let a stalled client block the server forever */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	ConnInit(&conn, fd);
	len = ConnReadLine(&conn);

	if ((len < 0) || !ParseRequest(conn.buf, len, &req)) {
		fprintf(stderr, "[%s] Invalid request\n", peerStr);
		SendReply(fd, -1, "invalid request");
		return;
	}

	printf("[%s] jaggd", peerStr);
	for (i = 1; i < req.argc; i++) {
		printf(" %s", req.argv[i]);
	}
	printf("\n");

	if (req.nFiles &&
	    !ReceiveFiles(&conn, &req, tmpDir, sizeof(tmpDir), peerStr)) {
		SendReply(fd, -1, "file transfer failed");
		RemoveTmpDir(tmpDir, &req);
		FreeRequest(&req);
		return;
	}

	exitCode = ExecuteRequest(&req, tmpDir[0] ? tmpDir : NULL, cmd, fd);

	RemoveTmpDir(tmpDir, &req);
	FreeRequest(&req);

	printf("[%s] exit %d\n\n", peerStr, exitCode);
	fflush(stdout);

	SendReply(fd, exitCode, NULL);
}

int RunServer(const char *ip, const char *port, NetCommandFn cmd)
{
	struct addrinfo hints, *res, *ai;
	char addrStr[NI_MAXHOST + NI_MAXSERV + 4];
	int lfd = -1;
	int err;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;

	if ((err = getaddrinfo(ip, port, &hints, &res))) {
		fprintf(stderr, "Cannot resolve %s:%s: %s\n", ip, port,
			gai_strerror(err));
		return -1;
	}

	for (ai = res; ai; ai = ai->ai_next) {
		int one = 1;

		lfd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (lfd < 0) continue;

		setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

		if (!bind(lfd, ai->ai_addr, ai->ai_addrlen) &&
		    !listen(lfd, 8)) {
			PrintAddr(ai->ai_addr, addrStr, sizeof(addrStr));
			break;
		}

		close(lfd);
		lfd = -1;
	}

	if (lfd < 0) {
		fprintf(stderr, "Cannot listen on %s:%s: %s\n", ip, port,
			strerror(errno));
		freeaddrinfo(res);
		return -1;
	}

	freeaddrinfo(res);

	/* A client disconnecting early must not kill the server */
	signal(SIGPIPE, SIG_IGN);

	/* Keep the log readable when stdout is redirected to a file */
	setvbuf(stdout, NULL, _IOLBF, 0);

	printf("Server listening on %s\n\n", addrStr);

	for (;;) {
		struct sockaddr_storage peer;
		socklen_t peerLen = sizeof(peer);
		int fd = accept(lfd, (struct sockaddr *)&peer, &peerLen);

		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED) continue;
			perror("accept");
			close(lfd);
			return -1;
		}

		HandleConnection(fd, (struct sockaddr *)&peer, cmd);
		close(fd);
	}
}

/* ------------------------------------------------------------------------ */
/* Client                                                                   */
/* ------------------------------------------------------------------------ */

typedef struct {
	int arg;		/* Index into the sent "args" array */
	char *path;		/* Local path */
	const char *name;	/* Base name, points into path */
	char *sendArg;		/* Argument with path replaced by name */
	FILE *fp;
	uint32_t size;
} ClientFile;

/*
 * Opens the local file named by arg ("path" or "path,suboptions" when
 * hasSubOpts) and prepares the argument to send in its place.
 */
static bool PrepClientFile(ClientFile *cf, int argIdx, const char *arg,
			   bool hasSubOpts)
{
	size_t pathLen = hasSubOpts ? strcspn(arg, ",") : strlen(arg);
	const char *slash;
	long size;

	memset(cf, 0, sizeof(*cf));
	cf->arg = argIdx;

	if (!(cf->path = malloc(pathLen + 1))) return false;
	memcpy(cf->path, arg, pathLen);
	cf->path[pathLen] = '\0';

	slash = strrchr(cf->path, '/');
	cf->name = slash ? slash + 1 : cf->path;

	if (!IsSafeFileName(cf->name)) {
		fprintf(stderr, "Invalid file name '%s'\n", cf->path);
		return false;
	}

	if (!(cf->fp = fopen(cf->path, "rb"))) {
		fprintf(stderr, "Cannot open '%s': %s\n", cf->path,
			strerror(errno));
		return false;
	}

	if (fseek(cf->fp, 0, SEEK_END) || ((size = ftell(cf->fp)) < 0) ||
	    fseek(cf->fp, 0, SEEK_SET)) {
		fprintf(stderr, "Cannot determine size of '%s'\n", cf->path);
		return false;
	}

	if ((unsigned long)size > MAX_FILE_SIZE) {
		fprintf(stderr, "'%s' is too big\n", cf->path);
		return false;
	}
	cf->size = (uint32_t)size;

	cf->sendArg = malloc(strlen(cf->name) + strlen(arg + pathLen) + 1);
	if (!cf->sendArg) return false;
	strcpy(cf->sendArg, cf->name);
	strcat(cf->sendArg, arg + pathLen);

	return true;
}

static bool SendClientFile(int fd, ClientFile *cf, char *buf, size_t bufSize)
{
	uint32_t left = cf->size;

	printf("Sending %s (%" PRIu32 " bytes)...", cf->name, cf->size);
	fflush(stdout);

	while (left > 0) {
		size_t chunk = (left < bufSize) ? left : bufSize;

		if (fread(buf, 1, chunk, cf->fp) != chunk) {
			fprintf(stderr, "\nFailed to read '%s'\n", cf->path);
			return false;
		}
		if (!SendAll(fd, buf, chunk)) {
			fprintf(stderr, "\nFailed to send '%s': %s\n",
				cf->path, strerror(errno));
			return false;
		}
		left -= chunk;
	}

	printf("OK\n");
	return true;
}

typedef enum {
	REPLY_INVALID,
	REPLY_OUTPUT,
	REPLY_EXIT
} ReplyType;

/*
 * Handles one reply message from the server: {"out":"..."}, {"err":"..."}
 * or {"exit":n[,"error":"..."]}.
 */
static ReplyType HandleReplyLine(const char *json, size_t len, int *exitCode)
{
	JsonParser jp = { json, json + len };
	ReplyType type = REPLY_INVALID;

	if (!JsonExpect(&jp, '{')) return REPLY_INVALID;
	if (JsonExpect(&jp, '}')) return REPLY_INVALID;

	do {
		char *key = JsonParseString(&jp);
		char *str = NULL;
		bool ok;

		if (!key || !JsonExpect(&jp, ':')) {
			free(key);
			return REPLY_INVALID;
		}

		if (!strcmp(key, "out") || !strcmp(key, "err")) {
			FILE *out = (key[0] == 'o') ? stdout : stderr;

			if ((ok = (str = JsonParseString(&jp)) != NULL)) {
				fputs(str, out);
				fflush(out);
				if (type == REPLY_INVALID) type = REPLY_OUTPUT;
			}
		} else if (!strcmp(key, "error")) {
			if ((ok = (str = JsonParseString(&jp)) != NULL)) {
				fprintf(stderr, "Server error: %s\n", str);
			}
		} else if (!strcmp(key, "exit")) {
			ok = JsonParseInt(&jp, exitCode);
			type = REPLY_EXIT;
		} else {
			ok = JsonSkipValue(&jp, 0);
		}

		free(str);
		free(key);
		if (!ok) return REPLY_INVALID;
	} while (JsonExpect(&jp, ','));

	return JsonExpect(&jp, '}') ? type : REPLY_INVALID;
}

int RunClient(const char *ip, const char *port, int argc, char *argv[])
{
	static char buf[MAX_REQUEST_SIZE];
	static Conn conn;
	ClientFile files[MAX_FILES];
	const char *sendArgs[MAX_ARGS + 1];
	struct addrinfo hints, *res, *ai;
	size_t pos;
	ssize_t len;
	int nFiles = 0;
	int exitCode = -1;
	int fd = -1;
	int err;
	int i;

	if (argc - 1 > MAX_ARGS) {
		fprintf(stderr, "Too many arguments (max %d)\n", MAX_ARGS);
		return -1;
	}

	/*
	 * Find the arguments naming local files (mirrors ParseOptions()):
	 * -u[x[r]] file[,suboptions] and -wf file. -e names a file on the SD
	 * card, so it's not transferred.
	 */
	for (i = 1; i < argc; i++) {
		const bool isUpload = !strncmp(argv[i], "-u", 2) &&
			(strlen(argv[i]) <= 4);
		const bool isWriteFile = !strcmp(argv[i], "-wf");

		sendArgs[i] = argv[i];

		if ((isUpload || isWriteFile) && (i + 1 < argc)) {
			i++;
			sendArgs[i] = argv[i];

			if (nFiles >= MAX_FILES) {
				fprintf(stderr, "Too many files (max %d)\n",
					MAX_FILES);
				goto cleanup;
			}

			if (!PrepClientFile(&files[nFiles++], i - 1, argv[i],
					    isUpload)) {
				goto cleanup;
			}

			sendArgs[i] = files[nFiles - 1].sendArg;
		} else if ((!strcmp(argv[i], "-x") || !strcmp(argv[i], "-e")) &&
			   (i + 1 < argc)) {
			/* Skip the option's parameter */
			i++;
			sendArgs[i] = argv[i];
		}
	}

	/* Build {"args":[...],"files":[{"arg":n,"name":"...","size":n},...]} */
	pos = snprintf(buf, sizeof(buf), "{\"args\":[");
	for (i = 1; i < argc; i++) {
		if (i > 1) buf[pos++] = ',';
		if (!JsonAppendString(buf, sizeof(buf) - 1, &pos,
				      sendArgs[i])) {
			goto tooLong;
		}
	}
	pos += snprintf(buf + pos, sizeof(buf) - pos, "]");

	if (nFiles) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, ",\"files\":[");
		if (pos >= sizeof(buf)) goto tooLong;
		for (i = 0; i < nFiles; i++) {
			pos += snprintf(buf + pos, sizeof(buf) - pos,
					"%s{\"arg\":%d,\"name\":",
					i ? "," : "", files[i].arg);
			if ((pos >= sizeof(buf)) ||
			    !JsonAppendString(buf, sizeof(buf), &pos,
					      files[i].name)) {
				goto tooLong;
			}
			pos += snprintf(buf + pos, sizeof(buf) - pos,
					",\"size\":%" PRIu32 "}",
					files[i].size);
			if (pos >= sizeof(buf)) goto tooLong;
		}
		pos += snprintf(buf + pos, sizeof(buf) - pos, "]");
		if (pos >= sizeof(buf)) goto tooLong;
	}

	pos += snprintf(buf + pos, sizeof(buf) - pos, "}\n");
	if (pos >= sizeof(buf)) goto tooLong;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	if ((err = getaddrinfo(ip, port, &hints, &res))) {
		fprintf(stderr, "Cannot resolve %s:%s: %s\n", ip, port,
			gai_strerror(err));
		goto cleanup;
	}

	for (ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0) continue;
		if (!connect(fd, ai->ai_addr, ai->ai_addrlen)) break;
		close(fd);
		fd = -1;
	}

	if (fd < 0) {
		fprintf(stderr, "Cannot connect to jaggd server at %s:%s: %s\n",
			ip, port, strerror(errno));
		freeaddrinfo(res);
		goto cleanup;
	}

	freeaddrinfo(res);
	signal(SIGPIPE, SIG_IGN);

	if (!SendAll(fd, buf, pos)) {
		fprintf(stderr, "Failed to send command: %s\n",
			strerror(errno));
		goto cleanup;
	}

	for (i = 0; i < nFiles; i++) {
		if (!SendClientFile(fd, &files[i], buf, sizeof(buf))) {
			goto cleanup;
		}
	}

	shutdown(fd, SHUT_WR);

	/* Show the command's output until the server reports its result */
	ConnInit(&conn, fd);

	for (;;) {
		int result;

		if ((len = ConnReadLine(&conn)) < 0) {
			fprintf(stderr, "Connection to server lost\n");
			goto cleanup;
		}

		switch (HandleReplyLine(conn.buf, len, &result)) {
		case REPLY_OUTPUT:
			break;
		case REPLY_EXIT:
			exitCode = result;
			goto cleanup;
		default:
			fprintf(stderr, "Invalid reply from server\n");
			goto cleanup;
		}
	}

tooLong:
	fprintf(stderr, "Command line too long\n");

cleanup:
	if (fd >= 0) close(fd);

	for (i = 0; i < nFiles; i++) {
		if (files[i].fp) fclose(files[i].fp);
		free(files[i].path);
		free(files[i].sendArg);
	}

	return exitCode;
}
