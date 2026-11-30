/*
 * Browser contract coverage for the device name in the shell (#410).
 *
 * With several LibreEcho devices open, the menu, the collapsed mobile header and
 * the tab title must name the device being configured: hostname, plus the room
 * when one is set. A response without a field keeps the last known value, and
 * the name reaches the DOM as text only. app.js runs against a stubbed DOM.
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function classes() { return { add() {}, remove() {}, toggle() {} }; }
function element(id) {
    return { id, innerHTML: '', textContent: '', value: '', disabled: false, hidden: false,
        classList: classes(), style: {}, dataset: {}, onclick: null, onchange: null,
        title: '', addEventListener() {}, appendChild() {}, setAttribute() {},
        querySelectorAll() { return []; }, focus() {} };
}
const elements = new Map();
globalThis.document = {
    title: '',
    querySelector(s) {
        if (s.startsWith('#')) {
            const id = s.slice(1);
            if (!elements.has(id)) elements.set(id, element(id));
            return elements.get(id);
        }
        return element(s);
    },
    querySelectorAll() { return []; },
    createElement: tag => element(tag),
    addEventListener() {}, body: element('body'), activeElement: null
};
globalThis.window = { addEventListener() {} };
globalThis.location = { pathname: '/', hash: '', host: 'fake-device', replace() {} };
globalThis.history = { pushState() {}, replaceState() {} };
function storage() {
    const m = new Map();
    return { getItem: k => m.get(k) || null, setItem: (k, v) => m.set(k, String(v)),
        removeItem: k => m.delete(k), clear: () => m.clear() };
}
globalThis.localStorage = storage();
globalThis.sessionStorage = storage();
globalThis.confirm = () => false;
globalThis.prompt = () => '';
globalThis.fetch = () => Promise.reject(new Error('startup fetch intentionally unavailable'));
globalThis.URL = { createObjectURL: () => 'blob:unused', revokeObjectURL() {} };

vm.runInThisContext(fs.readFileSync('web/js/app.js', 'utf8'), { filename: 'app.js' });
const setDeviceName = vm.runInThisContext('setDeviceName');
const state = vm.runInThisContext('state');
const el = id => document.querySelector('#' + id);

const html = fs.readFileSync('web/index.html', 'utf8');
assert(/id="sidebar-device" hidden/.test(html), 'sidebar device line starts hidden');
assert(/id="header-device" hidden/.test(html), 'mobile header device line starts hidden');

state.page = 'Audio';
setDeviceName({ hostname: 'kitchen-echo', room: '' });
for (const id of ['sidebar-device', 'header-device']) {
    assert.strictEqual(el(id).textContent, 'kitchen-echo', id + ': hostname');
    assert.strictEqual(el(id).hidden, false, id + ': shown');
}
assert.strictEqual(document.title, 'Audio · kitchen-echo · LibreEcho', 'tab title names the device');

setDeviceName({ hostname: 'kitchen-echo', room: 'Kitchen' });
assert.strictEqual(el('sidebar-device').textContent, 'kitchen-echo · Kitchen', 'room is appended');
assert.strictEqual(el('sidebar-device').title, 'kitchen-echo · Kitchen', 'full name on hover');

// The network page only knows the hostname: a rename keeps the room.
setDeviceName({ hostname: 'living-room-echo' });
assert.strictEqual(el('header-device').textContent, 'living-room-echo · Kitchen', 'rename keeps the room');
assert.strictEqual(document.title, 'Audio · living-room-echo · LibreEcho', 'tab title follows a rename');

// Clearing the room drops it; the name is text, never markup.
setDeviceName({ hostname: '<b>x</b>', room: '' });
assert.strictEqual(el('sidebar-device').textContent, '<b>x</b>', 'name is set as text');
assert.strictEqual(el('sidebar-device').innerHTML, '', 'name never reaches innerHTML');

// A response without a hostname keeps the last known one.
setDeviceName({});
assert.strictEqual(el('sidebar-device').textContent, '<b>x</b>', 'empty response keeps the name');
console.log('device name UI: ok');
