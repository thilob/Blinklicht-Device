"""Build the gzip-compressed UI into flash without touching LittleFS."""
import gzip
from pathlib import Path

Import("env")

ui = Path(env.subst("$PROJECT_DIR")) / "data" / "index.html"
output = Path(env.subst("$BUILD_DIR")) / "generated"
output.mkdir(parents=True, exist_ok=True)
target = output / "web_ui.h"
html = ui.read_text(encoding="utf-8")
css = ui.with_name("style.css").read_text(encoding="utf-8")
js = ui.with_name("app.js").read_text(encoding="utf-8")
html = html.replace('<link rel="stylesheet" href="style.css">', f"<style>{css}</style>")
html = html.replace('<script src="app.js"></script>', f"<script>{js}</script>")
data = gzip.compress(html.encode("utf-8"), compresslevel=9, mtime=0)
rows = (",".join(map(str, data[i:i+32])) for i in range(0, len(data), 32))
header = "#pragma once\nstatic const unsigned char webUi[] PROGMEM = {\n" + ",\n".join(rows) + "\n};\n"
if not target.exists() or target.read_text() != header:
    target.write_text(header, encoding="ascii")
env.Append(CPPPATH=[str(output)])
