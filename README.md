Open JagGD: Reverse-Engineered Jaguar GameDrive Utility
=======================================================

This program is an alternate version of the jaggd.exe utility released
on the AtariAge forums by SainT, the developer of the Jaguar GameDrive. For
more information on the original program, please see this forum post:

https://atariage.com/forums/topic/307865-command-line-tools

This program attempts to emulate the behavior of jaggd.exe as closely as
possible, with a few minor improvements. The behavior of the original
program was reverse engineered for the sole purpose of enabling interopability/
compatibility with the Jaguar GameDrive product's development features on Linux
and other non-windows operating systems.

Usage:
------

Run the program without any parameters to see the usage:

    Usage: jaggd [commands]
    
    -r         Reboot
    -rd        Reboot to debug stub
    -rr        Reboot and keep current ROM
    -wf file   Write file to SD card
    
    From stub mode (all ROM, RAM > $2000) --
    -u[x[r]] file[,a:addr,s:size,o:offset,x:entry]
               Upload to address with size and file offset and optionally execute
               directly or via reboot
    -e file[,size]
               Enable EEPROM file on memory card with given size in bytes (default 128)
    -x addr    Execute from address
    -xr        Execute via reboot
    
    Server/client mode --
    -s         Run as server, execute commands received from clients
    -c         Run as client, send commands to a server
    --ip addr  Server address to bind/connect to (default 127.0.0.1)
    --port n   Server port (default 4242)
    
    Prefix numbers with '$' or '0x' for hex, otherwise decimal is assumed.

On Linux/Unix, the program generally must be run with root permissions, e.g.
using sudo:

    $ sudo jaggd -rd

Server/client mode:
-------------------

Instead of running jaggd (as root) for every command, start it once as a
server and send commands from unprivileged clients:

    $ sudo jaggd -s --ip 127.0.0.1 --port 4242
    $ jaggd -c -rd
    $ jaggd -c -ux game.rom

The client sends its command line as one line of JSON, followed by the
contents of all local files it references (`-u`/`-ux`/`-uxr` and `-wf`), and
waits for the result. `-e` names a file on the SD card and is passed as-is:

    -> {"args":["-ux","game.rom,a:$4000"],"files":[{"arg":1,"name":"game.rom","size":123456}]}
    -> <123456 bytes of game.rom>
    <- {"out":"Found Jaguar GameDrive - bus: 1 port: 2 device: 3\n"}
    <- {"out":"UPLOADING game.rom 123456 BYTES TO $4000..."}
    <- ...
    <- {"exit":0}

The server stores the files in a private temporary directory (keeping their
names, which jaggd uses for type detection and as the SD card file name), runs
the command exactly like a local jaggd invocation, removes the files again and
keeps running. Client and server can therefore be on different machines.

While the command runs, its output (including upload progress) is streamed back
as `{"out":...}` / `{"err":...}` messages, which the client writes to its own
stdout / stderr; the server echoes it on its console as well. The client exits
with the server's exit code. Each command runs in a separate process, so a USB
error does not take down the server.

The server has no authentication, and anyone who can connect can make it read
any file it can access (by
sending a server-side path in a hand-written request). Bind it only to trusted
interfaces (the default is localhost).

Building:
---------

The program requires gnumake, a C compiler (Only gcc has been tested), and
libusb-1.0 and its development packages to build on Linux. On Ubuntu, you can
install everything you need by running:

    # apt-get install git build-essential libusb-1.0-0-dev

Once these are installed, just type run 'make' to build the jaggd binary.
