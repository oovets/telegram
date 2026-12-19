#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
for job in tg_owt wallet local-codecs rnnoise tde2e; do
    while [[ ! -f "logs/$job.result" ]]; do sleep 5; done
    if [[ $(cat "logs/$job.result") != 0 ]]; then echo "$job failed"; exit 1; fi
done
python3 - <<'PY'
from pathlib import Path
for f in Path("local/tg_owt").rglob("*.cmake"):
    text=f.read_text()
    prefix=Path("/opt/homebrew/opt/ffmpeg@6")
    updated=text.replace(str(prefix.resolve()),str(Path("local/av").resolve())).replace(str(prefix),str(Path("local/av").resolve()))
    if text!=updated:
        f.write_text(updated)
PY
bash build-local.sh
