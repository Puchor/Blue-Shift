"""Only for the automatic test on Windows: a site with one pack of songs."""

import http.server
import io
import random
import re
import zipfile

noise = random.Random(1)
data = io.BytesIO()
with zipfile.ZipFile(data, "w", zipfile.ZIP_DEFLATED) as pack:
    for name in ["First", "Second 曲", "Third"]:
        folder = f"Pack/{name}/"
        pack.writestr(folder + "song.sm", f"#TITLE:{name};\n#ARTIST:Nobody;\n")
        pack.writestr(folder + "music.ogg", noise.randbytes(1_000_000))
PACK = data.getvalue()


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path == "/moved":
            self.send_response(302)
            self.send_header("Location", "pack.zip?x=1")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path == "/page":
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", "6")
            self.end_headers()
            self.wfile.write(b"<html>")
            return
        wanted = re.fullmatch(r"bytes=(\d*)-(\d*)", self.headers.get("Range", ""))
        first, last = 0, len(PACK) - 1
        if wanted and wanted[1]:
            first, last = int(wanted[1]), min(last, int(wanted[2] or last))
        elif wanted:
            first = max(0, len(PACK) - int(wanted[2]))
        self.send_response(206 if wanted else 200)
        if wanted:
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(PACK)}")
        self.send_header("Content-Length", str(last - first + 1))
        self.end_headers()
        self.wfile.write(PACK[first : last + 1])


http.server.ThreadingHTTPServer(("127.0.0.1", 8123), Handler).serve_forever()
