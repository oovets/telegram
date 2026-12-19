# Included into tdesktop via -DCMAKE_PROJECT_INCLUDE (see build-local.sh).
#
# Homebrew's ffmpeg (FFmpeg 8, libavcodec 63) installs its headers into
# /opt/homebrew/include, which Qt and other packaged deps add as -isystem
# before our own local/av/include. The app then compiled against FFmpeg 8
# headers while linking local/av's FFmpeg 6.1 (libavcodec 60) dylibs, so
# struct layouts disagreed and avcodec_free_context() crashed with
# "pointer being freed was not allocated".
#
# Putting local/av/include first in every target makes its headers win.
include_directories(BEFORE SYSTEM "$ENV{LibrariesPath}/local/av/include")
