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
echo "== Activating license keys on this machine"
"$CLT" -myqnx.user "$U" -myqnx.password "$P" -activateAll || true
# The Software Center reports the deployed-but-inactive key in its log; add + activate it.
KEY=$(grep -rhoE 'License key check failed: [A-Z0-9]{4}(-[A-Z0-9]{4}){4}' "$HOME/.qnx/swupdate" 2>/dev/null \
      | grep -oE '[A-Z0-9]{4}(-[A-Z0-9]{4}){4}' | tail -1)
if [ -n "$KEY" ]; then
  echo "== Adding and activating your deployed license key (${KEY:0:4}-...)"
  "$CLT" -myqnx.user "$U" -myqnx.password "$P" -addLicenseKey "$KEY"
fi
"$CLT" -listLicenseKeys | sed -E 's/([A-Z0-9]{4})(-[A-Z0-9]{4}){4}/\1-XXXX-XXXX-XXXX-XXXX/g' || true

echo "== Installing QNX SDP 8.0 baseline into $DEST (several GB, this takes a while)"
"$CLT" -myqnx.user "$U" -myqnx.password "$P" -mirrorBaseline qnx800 -installBaseline com.qnx.qnx800 -destination "$DEST"
unset P

echo "== Done. Contents of $DEST:"
ls "$DEST"
echo "SDP INSTALL FINISHED"
