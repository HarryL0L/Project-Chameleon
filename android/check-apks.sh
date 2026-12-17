#!/bin/sh
# Checks the two built apps (build.gradle's flavours) for what keeps them
# apart: the standard app is an ordinary one; the sharedUid app shares Termux's
# user, runs every part of it in Termux's process, targets Termux's SDK level
# and is signed with Termux's test key.
#   sh android/check-apks.sh STANDARD.apk SHAREDUID.apk
# Needs aapt2 and apksigner from the Android SDK's build-tools.
set -eu
standard=$1 shared=$2
# The newest build-tools whose apksigner runs here (a newer one may need a
# newer Java than the one installed).
tools=
for d in $(ls -d "${ANDROID_HOME:?}"/build-tools/* | sort -rV); do
	if [ -x "$d/aapt2" ] && "$d/apksigner" --version >/dev/null 2>&1; then
		tools=$d
		break
	fi
done
[ -n "$tools" ] || { echo "check-apks: no build-tools with a working apksigner" >&2; exit 1; }
echo "check-apks: using $tools"
termux_cert=b6da01480eefd5fbf2cd3771b8d1021ec791304bdd6c4bf41d3faabad48ee5e1
fail=0
bad() { echo "check-apks: $*" >&2; fail=1; }

manifest() { "$tools/aapt2" dump xmltree --file AndroidManifest.xml "$1"; }
# The signer's certificate digest; apksigner's own words if it gives none.
cert() {
	out=$("$tools/apksigner" verify --print-certs "$1" 2>&1) || true
	digest=$(echo "$out" | sed -n 's/^.*[Ss]igner.* certificate SHA-256 digest: //p' | head -n 1)
	if [ -z "$digest" ]; then
		echo "check-apks: apksigner read no signer from $1:" >&2
		echo "$out" >&2
		echo none
	else
		echo "$digest"
	fi
}

m=$(manifest "$standard")
echo "$m" | grep -q sharedUserId && bad "the standard app shares a user"
echo "$m" | grep -q 'android:process' && bad "the standard app names a process"
c=$(cert "$standard")
[ "$c" = none ] && bad "the standard app's signer can't be read"
[ "$c" = "$termux_cert" ] && bad "the standard app is signed with Termux's test key"

m=$(manifest "$shared")
echo "$m" | grep -q 'sharedUserId.*="com.termux"' || bad "the sharedUid app doesn't share Termux's user"
echo "$m" | grep -q 'targetSdkVersion.*=28' || bad "the sharedUid app doesn't target SDK 28"
# One process line, the application's; no part may run anywhere else.
procs=$(echo "$m" | grep 'android:process' || true)
[ "$(echo "$procs" | grep -c .)" = 1 ] && echo "$procs" | grep -q '="com.termux"' ||
	bad "the sharedUid app doesn't run all of itself in Termux's process: $procs"
[ "$(cert "$shared")" = "$termux_cert" ] || bad "the sharedUid app isn't signed with Termux's test key"

[ "$fail" = 0 ] && echo "check-apks: both apps are what they should be"
exit "$fail"
