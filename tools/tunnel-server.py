#!/usr/bin/env python3
"""The public end of NSK's reverse tunnel: makes a board's SSH server
reachable from anywhere.

Run this on a machine with a public address (a small VPS will do):

    tools/tunnel-server.py --token SECRET            # board port 7000, user port 2222

On the board, put one line in /sd/tunnel.conf and reboot (or "start tunnel"):

    <this machine's address>:7000 SECRET

Then, from anywhere:

    ssh -p 2222 nsk@<this machine's address>

The board connects OUT to this script, so nothing needs opening in the
router in front of it. This script only copies bytes: SSH's encryption and
host key check run end to end, between your client and the board. The token
keeps strangers from posing as the board; it is not what protects the login.
One connection at a time.
"""
import argparse, asyncio, functools, hmac

print = functools.partial(print, flush=True)     # so that a log file shows it at once


class Relay:
    def __init__(self, token):
        self.token = token.encode()
        self.board = None                       # (reader, writer) of a board that is waiting
        self.go = None                          # set when a user has taken it

    async def on_board(self, reader, writer):
        peer = writer.get_extra_info("peername")[0]
        try:
            hello = await asyncio.wait_for(reader.readline(), 10)
        except (asyncio.TimeoutError, OSError):
            hello = b""
        want = b"NSK-TUNNEL " + self.token
        if not hmac.compare_digest(hello.strip(), want):
            print("refused a board connection from", peer)
            writer.close()
            return
        if self.board:                          # a newer connection replaces a stale one
            self.board[1].close()
        writer.write(b"OK\n")
        self.board, self.go = (reader, writer), asyncio.Event()
        mine, go = self.board, self.go
        print("board connected from", peer)
        while not go.is_set():                  # keep the path through the routers alive
            try:
                await asyncio.wait_for(go.wait(), 30)
            except asyncio.TimeoutError:
                try:
                    writer.write(b"PING\n")
                    await writer.drain()
                except OSError:
                    break
            if reader.at_eof() or self.board is not mine:
                break
        if self.board is mine and not go.is_set():
            self.board = None
            print("board went away")

    async def on_user(self, reader, writer):
        peer = writer.get_extra_info("peername")[0]
        if not self.board:
            print("user from", peer, "but no board is connected")
            writer.close()
            return
        (breader, bwriter), go = self.board, self.go
        self.board = None
        bwriter.write(b"GO\n")
        go.set()
        print("user from", peer, "joined to the board")

        async def copy(src, dst):
            try:
                while data := await src.read(65536):
                    dst.write(data)
                    await dst.drain()
            except OSError:
                pass
            finally:
                dst.close()

        await asyncio.gather(copy(reader, bwriter), copy(breader, writer))
        print("connection from", peer, "closed")


async def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--token", required=True, help="the same word as in the board's /sd/tunnel.conf")
    ap.add_argument("--board-port", type=int, default=7000)
    ap.add_argument("--user-port", type=int, default=2222)
    ap.add_argument("--bind", default="0.0.0.0")
    a = ap.parse_args()
    relay = Relay(a.token)
    boards = await asyncio.start_server(relay.on_board, a.bind, a.board_port)
    users = await asyncio.start_server(relay.on_user, a.bind, a.user_port)
    print("waiting for the board on port %d; users connect to port %d" % (a.board_port, a.user_port))
    async with boards, users:
        await asyncio.gather(boards.serve_forever(), users.serve_forever())


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
