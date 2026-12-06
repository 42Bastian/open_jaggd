/*
 * SPDX-License-Identifier: CC0-1.0
 *
 * Server/client mode: a jaggd server binds to an IP/port and executes command
 * lines received as JSON from jaggd clients.
 *
 * Protocol (one request per TCP connection):
 *
 *   client -> server: one line of JSON, followed by the raw contents of each
 *                     listed file, back to back, in the listed order:
 *
 *     {"args":["-rd","-ux","game.rom,a:$4000"],
 *      "files":[{"arg":2,"name":"game.rom","size":123456}]}\n
 *     <123456 bytes of game.rom>
 *
 *     "arg" is the index into "args" of the argument naming the file; that
 *     argument must start with "name" (optionally followed by ",suboptions").
 *     The server stores the file in a private temp dir and runs the command
 *     there.
 *
 *   server -> client: JSON lines with the command's output as it is produced,
 *                     then the result:
 *
 *     {"out":"text written to stdout"}\n
 *     {"err":"text written to stderr"}\n
 *     {"exit":0}\n              (or {"exit":-1,"error":"..."}\n)
 */

#ifndef NETMODE_H_
#define NETMODE_H_

#define NET_DEFAULT_IP   "127.0.0.1"
#define NET_DEFAULT_PORT "4242"

/* Executes one jaggd command line. argv[0] is the program name. */
typedef int (*NetCommandFn)(int argc, char *argv[]);

/* Serves forever, returns only on setup failure. */
extern int RunServer(const char *ip, const char *port, NetCommandFn cmd);

/* Sends argv[1..argc-1] to the server, returns the server's exit code. */
extern int RunClient(const char *ip, const char *port, int argc, char *argv[]);

#endif /* NETMODE_H_ */
