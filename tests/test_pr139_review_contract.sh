#!/bin/sh
set -eu

grep -q 'clear-wifi-mac' web/js/app.js
grep -q "wifi_mac:''" web/js/app.js
grep -q 'method_not_allowed(r);return;' src/api.c
grep -q 'LE_TLS_AVAILABLE' Makefile src/api.c
grep -q 'strlen(users_path)+strlen(".sessions")' src/api.c
grep -q 'BT_STATUS_BOND_NAME_MAX' src/adapter/btd.c
grep -q 'save-bt-mac.*disabled' web/js/bluetooth.js
! grep -q 'SIM_DEVICE_CLEAR_KEY' web/js/app.js
grep -q 'address_configured' src/api.c
grep -q 'start_api_worker(c->fd,api,&q)' src/http_server.c
grep -q 'allowUnavailable:true' web/js/bluetooth.js
! grep -q 'survives a reboot or a change of address' web/js/app.js
! grep -q '},125);goto done' src/http_server.c
grep -q 'sizeof("{\\"ok\\":false' src/http_server.c
grep -q 'allowUnavailable:true' web/js/bluetooth.js
# The helper must still reject real HTTP/API failures while allowing only the
# explicit successful unavailable payload.
grep -q '!res.ok||!body.ok||(body.data?.unavailable===true&&!allowUnavailable)' web/js/app.js
printf '%s\n' 'PR 139 post-merge review contracts: ok'
