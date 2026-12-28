#!/bin/sh
# make-tarball.sh — assemble ladybird9-amd64.tar.gz for pac9's `tarball` install:
# the cross-compiled Ladybird browser, its 5 helper processes, resources, ICU
# data, the gl9win2 presenter, and an rc launcher — laid out at / . Contents:
#   /usr/glenda/ladybird9/bin/ladybird              main UI (resource-root anchor)
#   /usr/glenda/ladybird9/libexec/{WebContent,Compositor,RequestServer,
#                                  ImageDecoder,WebWorker}   helper processes
#   /usr/glenda/ladybird9/share/Lagom/...           themes, fonts, about pages
#   /usr/glenda/ladybird9/share/icu/icudt78l.dat    ICU data (ICU_DATA env)
#   /usr/glenda/ladybird9/bin/gl9win2               libdraw window presenter (native;
#                                                   package-PRIVATE: alacritty9/dosbox9
#                                                   also ship /amd64/bin/gl9win2, and
#                                                   pac9 uninstall of one would delete
#                                                   a shared copy under the other)
#   /rc/bin/ladybird                                launcher: gl9win2 + browser
#   /sys/lib/pac9/changelog/ladybird9               pac9 changelog
#
# The prefix is /usr/glenda/ladybird9 because the browser derives its resource
# root from argv[0] (find_prefix -> <prefix>/share/Lagom, LibWebView/Utilities.cpp).
# Ladybird can't build on 9front (needs host clang/cmake/rust), so this ships the
# Mac-cross-compiled a.out artifacts, exactly like rust9.
#
# Prereqs:
#   - the ladybird9 build: ladybird9/host/build-ladybird.sh (bin/ladybird +
#     libexec/* + share/Lagom), CC9_LIBCC9CXX=<known-good runtime archive>
#   - ICU data: ladybird9/_out/deps/share/icu/78.3/icudt78l.dat
#   - gl9win2 (with the GL9B op): release/prebuilt/gl9win2, built on a 9front box
#     via alacritty9/win/mkfile (objtype=amd64; mk)
#
# Publish as a VERSIONED GitHub release (pac9 doctrine: a registry version
# column requires an immutable URL, so the tag embeds the version):
#   V=0.1.0
#   gh release create ladybird9-v$V ladybird9-amd64.tar.gz -t "ladybird9 v$V — Ladybird for 9front"
set -e
HERE=$(cd "$(dirname "$0")" && pwd); LB9=$(dirname "$HERE"); AGENT9=$(dirname "$LB9")
BUILD="${LB9_BUILD:-$LB9/_out/build}"
ICU_DAT="${ICU_DAT:-$LB9/_out/deps/share/icu/78.3/icudt78l.dat}"
GL9WIN2="${GL9WIN2:-$HERE/prebuilt/gl9win2}"
STAGE="$HERE/stage"; TARBALL="$HERE/ladybird9-amd64.tar.gz"

[ -f "$BUILD/bin/ladybird" ] || { echo "missing $BUILD/bin/ladybird — build ladybird9 first"; exit 1; }
[ -f "$ICU_DAT" ]           || { echo "missing $ICU_DAT — build the ICU dep first"; exit 1; }
[ -f "$GL9WIN2" ]           || { echo "missing $GL9WIN2 — build gl9win2 (GL9B) on a 9front box"; exit 1; }
[ -d "$BUILD/share/Lagom" ] || { echo "missing $BUILD/share/Lagom resources"; exit 1; }

P="$STAGE/usr/glenda/ladybird9"
rm -rf "$STAGE"
mkdir -p "$P/bin" "$P/libexec" "$P/share/icu" "$STAGE/rc/bin" \
         "$STAGE/sys/lib/pac9/changelog"

# cc9-link already emits the final a.out (file == "data"); ship as-is (no elf2aout).
cp "$BUILD/bin/ladybird" "$P/bin/ladybird"
for h in WebContent Compositor RequestServer ImageDecoder WebWorker; do
	cp "$BUILD/libexec/$h" "$P/libexec/$h"
done
chmod +x "$P/bin/ladybird" "$P/libexec/"*

cp -R "$BUILD/share/Lagom" "$P/share/Lagom"
cp "$ICU_DAT" "$P/share/icu/icudt78l.dat"

# CA bundle (Mozilla roots via curl.se): stock 9front has no public CA bundle at
# curl's compiled-in /sys/lib/tls/ca.pem, so HTTPS failed until the user hand-
# fetched one (issue #23). Bundle it and point RequestServer at it via the
# launcher's --certificate, so HTTPS works out of the box.
cp "$HERE/../port/assets/certs/ca.pem" "$P/share/ca.pem"
cp "$GL9WIN2" "$P/bin/gl9win2"
chmod +x "$P/bin/gl9win2"

# Launcher: run the browser interactively under the gl9win2 presenter (the
# package-private copy — see the header note about the /amd64/bin collision).
# LibDatabase opens SQLite with the "unix-none" VFS on Plan 9 (no fcntl locks)
# so a persistent profile opens, renders, and — since the cc9 FIONREAD poll fix
# — reopens cleanly on the next launch. So we ship a PERSISTENT profile by
# default (history/cookies survive restarts); --disable-sql-database stays off.
cat > "$STAGE/rc/bin/ladybird" <<'EOF'
#!/bin/rc
# ladybird9: the real Ladybird browser on 9front (interactive, via gl9win2).
#   ladybird https://example.com     open a page
#   ladybird --headless --screenshot-path shot.png <url>   (run the binary directly)
#
# stderr goes to $log, NOT to the window. gl9win2 draws into the window it is
# started in (initdraw takes over the current one, as any Plan 9 graphics program
# does), but fd 2 still points at that same window's /dev/cons -- so rio
# faithfully draws every diagnostic as TEXT on top of the rendered page. That is
# what "terminal output over the browser" is: two writers, one window. Read the
# messages with:  cat /tmp/ladybird.log
#
# This does NOT cover kernel notes ("<prog> <pid>: suicide: ..."), which the
# kernel writes to the console directly rather than through fd 2; those appear
# only when a helper actually faults.
# e: what is set below stays out of the shell this was started from.
# n: a process group of its own, so that this script outlives a deleted window
#    and can clear away the helpers (see the end).
rfork en
fn sighup {}    # rio sends this when the window is deleted
log=/tmp/ladybird.log
ICU_DATA=/usr/glenda/ladybird9/share/icu
# Per-process resource caps (cc9 reads these at startup; inherited by every
# helper). They keep a heavy client-rendered SPA (e.g. youtube.com) from
# exhausting memory or the process table and faulting gefs -- i.e. from taking
# the whole box down instead of just failing the page. Tune per box: a bigger
# box can raise them; export your own value before running to override.
#   CC9_AS_LIMIT_MB   -- max heap (MiB) per process; malloc returns NULL past it
#   CC9_NPROC_LIMIT   -- max threads AND forked children per process (EAGAIN past it)
#
# 2500, not 1024: youtube.com's WebContent alone peaks ~2.3 GiB. At 1024 the
# page dies of bad_alloc mid-load and "does not load at all". The limits are
# soft (the process fails, the box survives), so the higher default only costs
# memory a heavy page genuinely uses.
if(~ $#CC9_AS_LIMIT_MB 0) CC9_AS_LIMIT_MB=2500
if(~ $#CC9_NPROC_LIMIT 0) CC9_NPROC_LIMIT=400
# Poll-ring growth CEILING (bytes). cc9 emulates readiness with a per-fd ring;
# without headroom a multi-MB response (youtube ships a 10 MB script bundle)
# stalls behind Plan 9's fixed 256 KiB pipe buffer and the page never finishes.
# A ceiling, not an allocation: rings start at 64 KiB and grow only on the few
# fds that actually carry bulk data.
if(~ $#CC9_POLL_RING 0) CC9_POLL_RING=8388608
# Persistent profile: the HTTP disk cache and the JS bytecode cache live there,
# so revisits stop refetching. Cookies, logins and history live there too.
prof=$home/lib/ladybird-profile
mkdir -p $prof >[2]/dev/null
# One shared-memory segment for all of the browser's processes. A Plan 9 process
# has room for five; with one per peer the browser goes blank after a few sites.
# The name ends in this script's pid. A name keeps its memory, so first remove
# those of browsers that are gone (window deleted, killed).
for(s in '#g'/shma.*)
	if(! test -d /proc/`{echo $s | sed 's/.*shma\.//'})
		rm -f $s >[2]/dev/null
# SQLite runs without file locks here: only one browser at a time may use the
# profile's database. A second one runs without saved cookies and history.
nosql=()
for(i in 1 2 3 4 5) if(test -d '#g'/shma.*) sleep 1    # one that is just closing
for(s in '#g'/shma.*)
	if(test -d $s) nosql='--disable-sql-database'
CC9_SHM_ARENA=shma.$pid
/usr/glenda/ladybird9/bin/gl9win2 /usr/glenda/ladybird9/bin/ladybird '--profile-path' $prof $nosql '--certificate' /usr/glenda/ladybird9/share/ca.pem $* >[2]$log
# The helpers hold each other's pipes open and do not always notice that the
# browser is gone. Stop what is left of this group, but not this script.
sleep 1
group=`{cat /proc/$pid/noteid}
for(f in `{grep -l '^ *'$group'$' /proc/*/noteid >[2]/dev/null}){
	p=`{echo $f | sed 's/^.proc.//; s/.noteid$//'}
	if(! ~ $p $pid) echo kill >/proc/$p/ctl >[2]/dev/null
}
sleep 1
rm -f '#g/'$CC9_SHM_ARENA >[2]/dev/null
exit
EOF
chmod +x "$STAGE/rc/bin/ladybird"

cp "$HERE/CHANGELOG" "$STAGE/sys/lib/pac9/changelog/ladybird9"

# ustar so 9front's tar reads it; COPYFILE_DISABLE stops macOS ._* junk.
( cd "$STAGE" && COPYFILE_DISABLE=1 tar --format ustar -czf "$TARBALL" usr rc sys )
echo "-> $TARBALL  ($(du -h "$TARBALL" | cut -f1))"
echo "registry entry (tab-separated: name url subdir recipe deps version):"
echo "ladybird9	-	.	tarball https://github.com/Alino/agent9/releases/download/ladybird9-v0.2.0/ladybird9-amd64.tar.gz	-	0.2.0"
