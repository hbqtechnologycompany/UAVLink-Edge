"""Dong goi mot trang web: chen style.css va app.js vao trang (trinh duyet chi phai tai mot file),
bo khoang trang dau dong roi gzip. mtime = 0 de ket qua khong doi giua cac lan build."""
import gzip
import pathlib
import sys

src = pathlib.Path(sys.argv[1])
text = src.read_text(encoding="utf-8")
for tag, name, wrap in (
    ('<link rel="stylesheet" href="/style.css">', "style.css", "<style>%s</style>"),
    ('<script src="/app.js"></script>', "app.js", "<script>%s</script>"),
):
    if tag not in text:
        sys.exit(f"{src.name}: thieu {tag}")
    text = text.replace(tag, wrap % (src.parent / name).read_text(encoding="utf-8"))
lines = (line.strip() for line in text.splitlines())
data = "\n".join(line for line in lines if line).encode("utf-8")
pathlib.Path(sys.argv[2]).write_bytes(gzip.compress(data, 9, mtime=0))
