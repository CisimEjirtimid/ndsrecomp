"""A stand-in for RetroAchievements' server, with achievements of our own.

ra_server.py TEST            run the test program against it, then check what
                             it was asked against their rules for ports
ra_server.py --serve PORT    leave it running, for a window
                             (NDS_RA_HOST=http://127.0.0.1:PORT)
The login is player / secret. An achievement is `address=value` in LIST.
"""
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl

LIST = [(11, "First", "The byte at 0x100 becomes 1", 5, "0xH000100=1_d0xH000100=0"),
        (12, "Second", "The byte at 0x101 becomes 1", 10, "0xH000101=1_d0xH000101=0"),
        (13, "Third", "In the data TCM", 25, "0xH1000010=7_d0xH1000010!=7"),
        (14, "Fourth", "Earned before", 1, "0xH000102=1")]
earned = {14: int(time.time()) - 86400}
asked = []
fail = {"award": 0}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def answer(self, body, status=200):
        data = body.encode() if isinstance(body, str) else json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self.answer({"Success": False, "Error": "not here"}, 404)

    def do_POST(self):
        q = dict(parse_qsl(self.rfile.read(int(self.headers["Content-Length"])).decode()))
        asked.append((self.headers["User-Agent"], q))
        r = q.get("r")
        if r == "login2":
            if q.get("u", "").lower() != "player" or (q.get("p") != "secret" and q.get("t") != "tok123"):
                return self.answer({"Success": False, "Error": "Invalid user/password combination.",
                                    "Code": "invalid_credentials", "Status": 401}, 401)
            return self.answer({"Success": True, "User": "Player", "Token": "tok123", "Score": 0,
                                "SoftcoreScore": 1, "Messages": 0})
        if q.get("t") != "tok123":
            return self.answer({"Success": False, "Error": "no token"}, 401)
        if r == "achievementsets":
            return self.answer({
                "Success": True, "GameId": 1, "Title": "Test", "ConsoleId": 18,
                "ImageIconUrl": "", "RichPresenceGameId": 1, "RichPresencePatch": "",
                "Sets": [{"AchievementSetId": 1, "GameId": 1, "Title": "Test", "Type": "core",
                          "ImageIconUrl": "", "Leaderboards": [], "Achievements": [
                              {"ID": i, "Title": t, "Description": d, "Flags": 3, "Points": p,
                               "MemAddr": m, "Author": "x", "BadgeName": "00000", "Created": 1,
                               "Modified": 1} for i, t, d, p, m in LIST]}]})
        if r == "startsession":
            return self.answer({"Success": True, "HardcoreUnlocks": [], "ServerNow": int(time.time()),
                                "Unlocks": [{"ID": i, "When": w} for i, w in earned.items()]})
        if r == "awardachievement":
            if fail["award"]:
                fail["award"] -= 1
                return self.answer("<html>503 Service Unavailable</html>", 503)
            earned.setdefault(int(q["a"]), int(time.time()))
            return self.answer({"Success": True, "Score": 0, "SoftcoreScore": 1,
                                "AchievementID": int(q["a"]),
                                "AchievementsRemaining": len(LIST) - len(earned)})
        self.answer({"Success": True})


def main():
    serve = sys.argv[1] == "--serve"
    server = ThreadingHTTPServer(("127.0.0.1", int(sys.argv[2]) if serve else 0), Handler)
    if serve:
        LIST.append((15, "Fifth", "Six hundred frames of play", 3, "0=0.600."))
        print("serving", server.server_port, flush=True)
        def show():
            seen = 0
            while True:
                time.sleep(0.2)
                for ua, q in asked[seen:]:
                    print(ua, {k: v for k, v in q.items() if k not in "pt"}, flush=True)
                    seen += 1
        threading.Thread(target=show, daemon=True).start()
        return server.serve_forever()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    fail["award"] = 2  # sent again at once, then after a second, with a notice
    with tempfile.TemporaryDirectory() as folder:
        rom = os.path.join(folder, "game.nds")
        with open(rom, "wb") as f:
            f.write(bytes(0x10000))
        code = subprocess.run([sys.argv[1], folder, rom], timeout=60, env={
            **os.environ, "NDS_RA_HOST": f"http://127.0.0.1:{server.server_port}"}).returncode
    assert code == 0, f"the test program ended with {code}: {[q for _, q in asked]}"
    agents = {ua for ua, _ in asked}
    assert len(agents) == 1, agents
    assert re.fullmatch(r"[A-Za-z0-9-]+/[0-9.]+ \(Windows [0-9.]+\) rcheevos/\S+", *agents), agents
    for _, q in asked:
        assert ("p" in q) <= (q["r"] == "login2"), "the password went elsewhere"
        assert q.get("h", "0") == "0", f"hardcore: {q}"
    awards = [int(q["a"]) for _, q in asked if q["r"] == "awardachievement"]
    assert sorted(set(awards)) == [11, 13], awards
    assert awards.count(11) == 3, "the failed one was not sent again"
    print("ok:", *agents)


main()
