/* "Connected before, not since": the Home Assistant panel asks the owner to set
 * the connection up again only when HA was seen before and has stayed away. */
'use strict';
const fs = require('fs');
const vm = require('vm');
const src = fs.readFileSync(__dirname + '/../web/js/integrations-ui.js', 'utf8');
const start = src.indexOf('const HOME_ASSISTANT_LOST_NOTICE');
const app = fs.readFileSync(__dirname + '/../web/js/app.js', 'utf8');
const haLost = app.match(/function haLost\([^)]*\)\{[^\n]*\}/);
if (!haLost) throw new Error('haLost not found in app.js');
const end = src.indexOf('function homeAssistantSetupPanel(');
if (start < 0 || end < start) throw new Error('reconnect notice not found');
const ctx = { esc: s => String(s).replace(/[&<>"']/g, c => '&#' + c.charCodeAt(0) + ';') };
vm.runInNewContext(haLost[0] + '\n' + src.slice(start, end) + '\nthis.notice=homeAssistantLostNotice;', ctx);
let failures = 0;
function check(cond, msg) { console.log((cond ? '  ok: ' : '  FAIL: ') + msg); if (!cond) failures++; }
const now = 1_800_000_000;
const pipe = (ha, mode = 'home-assistant') => ({ mode, home_assistant: { ready: true, connected: false, ...ha } });
check(ctx.notice(true, pipe({ last_connected: now - 3600 }), now).includes('has not reconnected'), 'seen an hour ago and not connected: asks to set it up again');
check(ctx.notice(true, pipe({ last_connected: now - 3600 }), now).includes('id="ha-lost"'), 'notice has a stable id');
check(ctx.notice(true, pipe({ last_connected: now - 120 }), now) === '', 'a short outage (reboot, HA restart) stays quiet');
check(ctx.notice(true, pipe({ last_connected: 0 }), now) === '', 'never connected: the normal setup steps are enough');
check(ctx.notice(true, pipe({}), now) === '', 'older daemon without the field: quiet');
check(ctx.notice(true, pipe({ last_connected: now - 3600, connected: true }), now) === '', 'connected now: quiet');
check(ctx.notice(true, pipe({ last_connected: now - 3600, ready: false }), now) === '', 'satellite not ready: the readiness status explains it instead');
check(ctx.notice(false, pipe({ last_connected: now - 3600 }), now) === '', 'Home Assistant integration off: quiet');
check(ctx.notice(true, pipe({ last_connected: now - 3600 }, 'local'), now) === '', 'another voice mode: quiet');
if (failures) { console.log(`ha reconnect UI: ${failures} check(s) failed`); process.exit(1); }
console.log('ha reconnect UI: ok');
