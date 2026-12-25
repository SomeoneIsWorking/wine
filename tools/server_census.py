#!/usr/bin/env python3
#
# Counts of the processes Wine starts and of the requests they make to its server
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 2.1 of the License, or (at your option) any later version.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# Lesser General Public License for more details.
#
# You should have received a copy of the GNU Lesser General Public
# License along with this library; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
"""Names every process Wine starts and every request made to its server, with count and time.

    server_census.py run --out DIR -- wine program.exe     one start, from no server at all to the program's end
    server_census.py run --out DIR --ready game.exe --settle 30 --play 5 -- LAUNCHER...
                                                           the start until game.exe runs its own code, then five
                                                           seconds of it, thirty seconds later
    server_census.py read DIR                              the counts in a folder, copied from a phone as well
    server_census.py watch DIR --play 5                    what is asked during five seconds, now
    server_census.py prove --out DIR -- wine case.exe      whether it counts right, by a program whose requests are
                                                           known (server_census_case.c beside this file)

The counts are written by Wine itself, by any program started with WINE_SERVER_CENSUS set to an existing folder's
absolute path. A client counts a request when it sends it and times it until it has the reply; the server counts it when
it has read it and times its handling. The two counts are compared: they differ only by requests under way and by
those of a process that was killed.

Requests are named from the source tree this file lies in, or --source, which has to have the protocol version of the
Wine that wrote the counts. --json writes everything to a file.
"""

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import time
from pathlib import Path

MAGIC = 0x31534E4353455257
REQUESTS = 512
HEAD = struct.Struct("<QIIQQQQ256s")
BODY = struct.Struct(f"<{3 * REQUESTS}Q")

# The concept each request belongs to; the first pattern that fits decides.
AREAS = (
    ("waits and signals", r"select|event_op|.*_(event|mutex|semaphore|keyed_event|timer)|get_timer_info|queue_apc"
                          r"|get_apc_result|get_inproc_.*|fsync_.*|allocate_reserve_object"),
    ("registry", r".*_key|.*_key_value|enum_key.*|flush_key_done|.*_registry|set_registry_notification"),
    ("windows and messages", r".*window.*|.*_message|.*_queue.*|.*_class|.*_class_info|.*_hook.*|.*caret.*|.*clipboard.*"
                             r"|.*desktop.*|.*winstation.*|.*_region|.*key_state|.*hotkey|.*rawinput.*|.*cursor.*"
                             r"|.*thread_input|set_user_input_time|get_message.*|track_mouse.*|.*win_timer|.*user_.*"
                             r"|get_process_idle_event|.*_atom.*|set_keyboard_repeat|set_parent|get_serial_info|set_serial_info"),
    ("memory", r".*mapping.*|.*map_.*|unmap_view|get_image_.*"),
    ("drivers", r".*device.*|set_irp_result|.*kernel_object.*|make_process_system|d3dkmt_.*|.*_controller"),
    ("handles and names", r"close_handle|dup_handle|set_handle_info|compare_objects|.*_directory|get_directory_entries"
                          r"|.*symlink|get_object_.*|set_object_permanence|.*security_object"),
    ("files and pipes", r".*file.*|.*_fd.*|get_handle_.*|flush|read|write|ioctl|.*pipe.*|.*socket.*|.*async.*|cancel_sync"
                        r"|.*completion.*|get_volume_info|read_.*change.*|.*console.*|.*mailslot.*|.*directory_.*"
                        r"|.*icmp.*|.*_endpoints|.*_connections"),
    ("processes and threads", r".*process.*|.*thread.*|get_startup_info|.*token.*|access_check|.*_job|.*job_.*|.*debug.*"
                              r"|.*exception.*|get_next_.*|get_system_handles|allocate_locally_.*"),
)  # fmt: skip


# What server_census_case.c asks for in each of its rounds.
CASE = {"create_event": 1, "create_mutex": 1, "get_key_value": 1, "send_message": 1, "open_key": 1, "close_handle": 3}
CASE_ROUNDS = 1000
CASE_PROCESSES = 3


# What select requests were for, counted in the last places (enum server_census_select).
SELECTS = ("look for queued calls", "sleep until a queued call", "suspended", "one object", "several objects", "other")


class Refused(Exception):
    pass


class Names:
    """The requests of one version of the protocol, in the order of their numbers."""

    def __init__(self, source):
        text = (source / "server/protocol.def").read_text()
        header = (source / "include/wine/server_protocol.h").read_text()
        self.requests = re.findall(r"^@REQ\((\w+)\)", text, re.M)
        self.version = int(re.search(r"SERVER_PROTOCOL_VERSION (\d+)", header).group(1))

    def of(self, number):
        return self.requests[number] if number < len(self.requests) else f"request {number}"


def area_of(name):
    return next((area for area, fits in AREAS if re.fullmatch(fits, name)), "other")


class Counts:
    """What one process, or the server, had counted at one moment."""

    def __init__(self, data):
        head = HEAD.unpack_from(data)
        self.magic, self.protocol, self.is_server, self.pid, self.start, self.ready, self.last = head[:7]
        self.name = head[7].split(b"\0")[0].decode(errors="replace").replace("\\", "/").rsplit("/", 1)[-1]
        numbers = BODY.unpack_from(data, HEAD.size)
        self.requests = {
            i: numbers[3 * i : 3 * i + 3] for i in range(REQUESTS - 8) if any(numbers[3 * i : 3 * i + 3])
        }
        self.selects = [numbers[3 * (REQUESTS - 8 + i)] for i in range(len(SELECTS))]

    def since(self, before):
        """Only what came after `before`, an earlier look at the same process; its longest wait is not known."""
        if before:
            self.selects = [now - old for now, old in zip(self.selects, before.selects)]
            self.requests = {
                number: (count - old[0], spent - old[1], 0)
                for number, (count, spent, _) in self.requests.items()
                if count != (old := before.requests.get(number, (0, 0, 0)))[0]
            }
        return self

    @property
    def count(self):
        return sum(count for count, _, _ in self.requests.values())

    @property
    def spent(self):
        return sum(spent for _, spent, _ in self.requests.values())


def look(folder):
    """{file: Counts} of every process that has begun to count."""
    found = {}
    for path in sorted(folder.iterdir()):
        data = path.read_bytes() if re.fullmatch(r"\d{20}-\d+", path.name) else b""
        if len(data) >= HEAD.size + BODY.size and struct.unpack_from("<Q", data)[0] == MAGIC:
            found[path.name] = Counts(data)
    return found


def between(before, after):
    return {name: counts.since(before.get(name)) for name, counts in after.items()}


class Report:
    def __init__(self, title, looked, names, seconds=None):
        self.title, self.seconds = title, seconds
        for counts in looked.values():
            if counts.protocol != names.version:
                raise Refused(
                    f"{counts.name} speaks version {counts.protocol} of the protocol and the source tree"
                    f" version {names.version}: name the right one with --source"
                )
        self.clients = [counts for counts in looked.values() if not counts.is_server]
        self.servers = [counts for counts in looked.values() if counts.is_server]
        self.selects = [sum(each) for each in zip(*(counts.selects for counts in self.clients))]
        self.rows = {}
        for side, all_counts in (("client", self.clients), ("server", self.servers)):
            for counts in all_counts:
                for number, (count, spent, longest) in counts.requests.items():
                    row = self.rows.setdefault(
                        names.of(number),
                        {"client": 0, "waited": 0, "longest": 0, "server": 0, "handled": 0},
                    )
                    row[side] += count
                    row["waited" if side == "client" else "handled"] += spent
                    if side == "client":
                        row["longest"] = max(row["longest"], longest)

    @property
    def total(self):
        return sum(row["client"] for row in self.rows.values())

    def areas(self):
        found = {}
        for name, row in self.rows.items():
            area = found.setdefault(area_of(name), {"client": 0, "waited": 0, "handled": 0})
            for key in area:
                area[key] += row[key]
        return sorted(found.items(), key=lambda one: -one[1]["client"])

    def lines(self, top):
        handled = sum(row["handled"] for row in self.rows.values())
        waited = sum(row["waited"] for row in self.rows.values())
        rate = f", {self.total / self.seconds:.0f} a second" if self.seconds else ""
        yield f"{self.title}: {self.total} requests{rate}; {waited / 1e6:.1f} ms from request to reply"
        if self.servers:
            missed = sum(abs(row["client"] - row["server"]) for row in self.rows.values())
            yield f"  the server worked {handled / 1e6:.1f} ms; its count and the clients' are {missed} apart"
        else:
            yield "  its server was started without counts"
        yield ""
        if self.seconds is None:
            begun = min(counts.start for counts in (*self.servers, *self.clients))
            yield "  process                          at ms   own code   requests    waited ms"
            for counts in sorted((*self.servers, *self.clients), key=lambda c: c.start):
                ready = f"{(counts.ready - begun) / 1e6:10.1f}" if counts.ready else " " * 10
                asked = "" if counts.is_server else f"{counts.count:11d} {counts.spent / 1e6:12.1f}"
                yield f"  {counts.name[:30]:30} {(counts.start - begun) / 1e6:8.1f} {ready}{asked}"
        else:
            yield "  process                         requests    waited ms"
            for counts in sorted(self.clients, key=lambda c: -c.count):
                if counts.count:
                    yield f"  {counts.name[:30]:30} {counts.count:9d} {counts.spent / 1e6:12.1f}"
        yield ""
        yield "  concept                         requests   share    waited ms    server ms"
        for name, area in self.areas():
            share = area["client"] / max(self.total, 1)
            yield f"  {name:30} {area['client']:9d} {share:7.1%} {area['waited'] / 1e6:12.2f} {area['handled'] / 1e6:12.2f}"
        yield ""
        yield "  request                         requests      mean us   longest us    server us"
        ranked = sorted(self.rows.items(), key=lambda one: -one[1]["client"])
        for name, row in ranked[:top]:
            count = max(row["client"], 1)
            longest = f"{row['longest'] / 1e3:12.1f}" if row["longest"] else " " * 12
            yield f"  {name:30} {row['client']:9d} {row['waited'] / count / 1e3:12.1f} " \
                  f"{longest} {row['handled'] / max(row['server'], 1) / 1e3:12.1f}"
        if len(ranked) > top:
            rest = sum(row["client"] for _, row in ranked[top:])
            yield f"  {len(ranked) - top} other kinds {' ' * 17} {rest:9d}"
        if any(self.selects):
            yield ""
            yield "  select was asked to             requests"
            for name, count in zip(SELECTS, self.selects):
                yield f"  {name:30} {count:9d}"

    def data(self):
        return {
            "title": self.title, "seconds": self.seconds, "requests": self.rows, "areas": dict(self.areas()),
            "selects": dict(zip(SELECTS, self.selects)),
            "processes": [
                {"name": c.name, "pid": c.pid, "server": bool(c.is_server), "start": c.start, "ready": c.ready,
                 "last": c.last, "requests": c.count, "waited": c.spent}
                for c in (*self.servers, *self.clients)
            ],
        }  # fmt: skip


def played(folder, seconds):
    """The counts of the next `seconds`, and how long that really was."""
    began, before = time.monotonic(), look(folder)
    time.sleep(seconds)
    after = look(folder)
    return between(before, after), time.monotonic() - began


def run(args, names):
    folder = args.out.resolve()
    folder.mkdir(parents=True, exist_ok=True)
    if look(folder):
        raise Refused(f"{folder} holds the counts of another run")
    program = subprocess.Popen(args.command, env=dict(os.environ, WINE_SERVER_CENSUS=str(folder)))
    if not args.ready:
        status = program.wait()
        yield Report("the start and the run", look(folder), names)
        if status:
            print(f"the command ended with status {status}", file=sys.stderr)
        return
    limit = time.monotonic() + args.limit
    while not any(c.ready and c.name.lower() == args.ready.lower() for c in look(folder).values()):
        if program.poll() is not None or time.monotonic() > limit:
            raise Refused(f"{args.ready} did not start")
        time.sleep(0.005)
    yield Report(f"until {args.ready} ran its own code", look(folder), names)
    if args.play:
        time.sleep(args.settle)
        looked, seconds = played(folder, args.play)
        yield Report(f"{seconds:.1f} s of play", looked, names, seconds=seconds)
    program.wait()


def prove(args, names):
    """Runs the known program without and with its rounds, and says what the counts got wrong."""
    wrong, asked = [], []
    # The first program of a session starts the desktop, which the two to compare must both find there.
    subprocess.run([*args.command, "0"], check=True, stdout=subprocess.DEVNULL)
    for rounds in (0, CASE_ROUNDS):
        folder = args.out.resolve() / str(rounds)
        folder.mkdir(parents=True)
        done = subprocess.run([*args.command, str(rounds)], env=dict(os.environ, WINE_SERVER_CENSUS=str(folder)),
                              check=True, stdout=subprocess.PIPE, text=True)  # fmt: skip
        looked = look(folder)
        program = Path(args.command[-1].replace("\\", "/")).name
        own = [counts for counts in looked.values() if counts.name == program]
        if len(own) != CASE_PROCESSES:
            wrong.append(f"{len(own)} processes of {program}, not {CASE_PROCESSES}")
        if not own:
            raise Refused(wrong[-1])
        asked.append({names.of(number): row for number, row in min(own, key=lambda c: c.start).requests.items()})
    for name in sorted({*asked[0], *asked[1]}):
        more = asked[1].get(name, (0,))[0] - asked[0].get(name, (0,))[0]
        if more != CASE.get(name, 0) * CASE_ROUNDS:
            wrong.append(f"{more} more {name}, not {CASE.get(name, 0) * CASE_ROUNDS}")
    took = int(re.search(r"open_key took (\d+) us", done.stdout).group(1))
    waited = (asked[1]["open_key"][1] - asked[0]["open_key"][1]) / 1e3
    print(f"open_key: {waited:.0f} us counted of the {took} us the program saw pass")
    if not 0.6 * took <= waited <= 1.05 * took:
        wrong.append("the time of open_key")
    print("\n".join(wrong) if wrong else "every count is right")
    return not wrong


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="what", required=True)
    for what in ("run", "read", "watch"):
        one = commands.add_parser(what)
        one.add_argument("--source", type=Path, default=Path(__file__).resolve().parent.parent,
                         help="the Wine source tree the requests are named from")  # fmt: skip
        one.add_argument("--top", type=int, default=25, help="how many requests to list (25)")
        one.add_argument("--json", type=Path, help="also write everything to this file")
        if what == "run":
            one.add_argument("--out", type=Path, required=True, help="a new folder for the counts")
            one.add_argument("--ready", metavar="PROGRAM", help="the start ends when this program runs its own code")
            one.add_argument("--settle", type=float, default=20, help="seconds from there to the play that is counted")
            one.add_argument("--play", type=float, default=0, help="how many seconds of play to count")
            one.add_argument("--limit", type=float, default=300, help="seconds the program may take to start")
            one.add_argument("command", nargs="+")
        else:
            one.add_argument("folder", type=Path)
            if what == "watch":
                one.add_argument("--play", type=float, default=5)
    proof = commands.add_parser("prove")
    proof.add_argument("--source", type=Path, default=Path(__file__).resolve().parent.parent)
    proof.add_argument("--out", type=Path, required=True, help="a new folder for the counts")
    proof.add_argument("command", nargs="+")
    args = parser.parse_args()
    try:
        names = Names(args.source)
        if args.what == "prove":
            sys.exit(0 if prove(args, names) else 1)
        if args.what == "run":
            reports = run(args, names)
        elif args.what == "read":
            looked = look(args.folder)
            if not looked:
                raise Refused(f"{args.folder} holds no counts")
            reports = [Report("all of it", looked, names)]
        else:
            looked, seconds = played(args.folder, args.play)
            reports = [Report(f"{seconds:.1f} s", looked, names, seconds=seconds)]
        kept = []
        for report in reports:
            print("\n".join(report.lines(args.top)), "\n", flush=True)
            kept.append(report.data())
        if args.json:
            args.json.write_text(json.dumps(kept, indent=1))
    except (Refused, OSError) as error:
        sys.exit(f"server_census.py: {error}")


if __name__ == "__main__":
    main()
