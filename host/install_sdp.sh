#!/bin/bash
# Installs QNX SDP 8.0 into ~/qnx800 using the QNX Software Center command-line tool.
# You type your myQNX credentials at the prompts; they are not stored by this script.
set -e
CLT="$HOME/qnx/qnxsoftwarecenter/qnxsoftwarecenter_clt"
DEST="$HOME/qnx800"
[ -x "$CLT" ] || { echo "QNX Software Center not found at $CLT"; exit 1; }

U="${1:-}"
[ -n "$U" ] || read -r -p "myQNX email: " U
echo "myQNX account: $U"
read -r -s -p "Type your myQNX password and press Enter (it stays hidden): " P; echo

echo "== Syncing your license keys"
"$CLT" -myqnx.user "$U" -myqnx.password "$P" -syncLicenseKeys
"$CLT" -listLicenseKeys || true

echo "== Installing QNX SDP 8.0 baseline into $DEST (several GB, this takes a while)"
"$CLT" -myqnx.user "$U" -myqnx.password "$P" -mirror -installBaseline com.qnx.qnx800 -destination "$DEST"
unset P

echo "== Done. Contents of $DEST:"
ls "$DEST"
echo "SDP INSTALL FINISHED"
