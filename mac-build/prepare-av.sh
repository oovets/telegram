#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
for name in ffmpeg@6 libheif; do
    cp -R /opt/homebrew/opt/$name/include/. local/av/include/
    cp -R /opt/homebrew/opt/$name/lib/. local/av/lib/
done
cp -P codecs/*/*/lib/*.dylib local/av/lib/
chmod -R u+w local/av
python3 - <<'PY'
from pathlib import Path
import subprocess as sp, ctypes
root=Path("local/av").resolve()
lib=root/"lib"
for item in [*lib.glob("pkgconfig/*.pc"), *lib.glob("cmake/*/*.cmake")]:
    data=item.read_text()
    for pkg in ["ffmpeg@6","libheif"]:
        prefix=Path("/opt/homebrew/opt")/pkg
        data=data.replace(str(prefix),str(root)).replace(str(prefix.resolve()),str(root))
    item.write_text(data)
for path in lib.glob("*.dylib"):
    if path.is_symlink(): continue
    paths=[line.strip().split(" (compatibility")[0] for line in sp.check_output(["otool","-L",path],text=True).splitlines()[1:] if line.strip()]
    options=["-id",str(lib/Path(paths[0]).name)]
    for old in paths[1:]:
        target=lib/Path(old).name
        new=str(target) if target.exists() else old.replace("@@HOMEBREW_PREFIX@@","/opt/homebrew")
        if new!=old: options.extend(["-change",old,new])
    sp.run(["install_name_tool",*options,path],check=True)
    sp.run(["codesign","--force","--sign","-",path],check=True)
for path in ["libavcodec.dylib","libavformat.dylib","libavfilter.dylib","libheif.dylib"]:
    ctypes.CDLL(str(lib/path))
    print("Loaded",path)
PY
