/* Exercise the real setup and network UI handlers, not only source contracts. */
'use strict';
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

function classList() {
    return { add() {}, remove() {}, toggle() {} };
}

function storage() {
    const values = new Map();
    return {
        getItem: key => values.get(key) || null,
        setItem: (key, value) => values.set(key, String(value)),
        removeItem: key => values.delete(key)
    };
}

function element(id = '') {
    return {
        id, innerHTML: '', textContent: '', value: '', disabled: false,
        hidden: false, required: false, dataset: {}, classList: classList(),
        style: { setProperty() {} }, onclick: null, onchange: null,
        addEventListener() {}, appendChild() {}, after() {}, focus() {},
        querySelector() { return null; }, querySelectorAll() { return []; },
        setAttribute() {}
    };
}

function button(classes, dataset) {
    const b = element();
    b.className = classes;
    b.dataset = dataset;
    b.closest = selector => selector === '.wifi-option' ? b.option : null;
    return b;
}

function installWifiMarkup(list) {
    let children = [];
    Object.defineProperty(list, 'innerHTML', {
        configurable: true,
        get: () => list._html || '',
        set: html => {
            list._html = html;
            children = [];
            const options = [...html.matchAll(
                /<div class="wifi-option[^>]*>([\s\S]*?)<\/div>/g
            )];
            for (const optionMatch of options) {
                const option = element();
                option.classList = classList();
                const selectMatch = optionMatch[1].match(
                    /class="wifi-select" data-ssid="([^"]*)" data-security="([^"]*)"/
                );
                if (!selectMatch) continue;
                const select = button('wifi-select', {
                    ssid: selectMatch[1], security: selectMatch[2]
                });
                select.option = option;
                option.querySelector = selector => selector === '.wifi-select' ? select : null;
                option.children = [select];
                children.push(select);
                const fallbackMatch = optionMatch[1].match(
                    /class="secondary compact wifi-wpa2"/
                );
                if (fallbackMatch) {
                    const fallback = button('secondary compact wifi-wpa2', {});
                    fallback.option = option;
                    option.children.push(fallback);
                    children.push(fallback);
                }
            }
        }
    });
    list.querySelectorAll = selector => children.filter(child =>
        selector === '.wifi-select' ? child.className === 'wifi-select' :
        selector === '.wifi-wpa2' ? child.className.includes('wifi-wpa2') : false
    );
    list.after = created => { list.afterElement = created; };
}

async function testSetupUi() {
    const elements = new Map();
    const wifiList = element('wifi-list');
    installWifiMarkup(wifiList);
    elements.set('wifi-list', wifiList);
    for (const id of [
        'setup-ssid', 'setup-security', 'setup-password', 'password-field', 'setup-error',
        'scan-wifi', 'setup-back', 'setup-next', 'step-count', 'setup-actions',
        'force-vendor-import', 'show-password', 'setup-volume', 'volume-output',
        'setup-sensitivity', 'sensitivity-output', 'setup-hostname',
        'hostname-preview', 'setup-ha-voice', 'setup-telemetry', 'setup-crash-reports'
    ]) elements.set(id, element(id));
    elements.get('setup-security').value = 'wpa2';
    const document = {
        querySelector: selector => selector.startsWith('#') ? elements.get(selector.slice(1)) || null : null,
        querySelectorAll: selector => selector === '.wifi-select' || selector === '.wifi-wpa2' ?
            wifiList.querySelectorAll(selector) : [],
        createElement: tag => element(tag),
        addEventListener() {}
    };
    const calls = [];
    const context = {
        console, document, window: {}, location: { replace() {} },
        sessionStorage: storage(), setTimeout() {}, clearTimeout() {},
        confirm: () => false,
        fetch: async (url) => {
            calls.push(url);
            const data = url.endsWith('/config') ? { csrf_token: 'test', bootstrap_required: true } :
                { networks: [
                    { ssid: 'Transition', security: 'wpa3-transition', capabilities: 'WPA2-PSK, WPA3-SAE', wpa2_attempt: true, signal: 80 },
                    { ssid: 'WPA3 only', security: 'wpa3-only', capabilities: 'WPA3-SAE', wpa2_attempt: false, signal: 70 },
                    { ssid: 'Open', security: 'open', capabilities: 'open', wpa2_attempt: false, signal: 60 }
                ] };
            return { ok: true, json: async () => ({ ok: true, data }) };
        }
    };
    vm.createContext(context);
    vm.runInContext(fs.readFileSync('web/js/setup.js', 'utf8'), context, { filename: 'setup.js' });
    await Promise.resolve();
    await vm.runInContext('setup.hardwareReady = true; scan()', context);

    const selectButtons = wifiList.querySelectorAll('.wifi-select');
    assert.strictEqual(selectButtons.length, 3);
    await selectButtons[0].onclick();
    assert.strictEqual(elements.get('setup-ssid').value, '',
        'WPA3 transition row must remain informational until Try WPA2');
    assert.strictEqual(elements.get('setup-security').value, 'wpa2');
    await selectButtons[1].onclick();
    assert.strictEqual(elements.get('setup-ssid').value, '',
        'WPA3-only row must remain informational');
    const fallback = wifiList.querySelectorAll('.wifi-wpa2')[0];
    await fallback.onclick();
    assert.strictEqual(elements.get('setup-ssid').value, 'Transition');
    assert.strictEqual(elements.get('setup-security').value, 'wpa2');
}

async function testNetworkUi() {
    const elements = new Map();
    const content = element('content');
    const nav = element('nav');
    const body = element('body');
    const wifiResults = element('wifi-results');
    let children = [];
    let wifiChildren = [];
    Object.defineProperty(wifiResults, 'innerHTML', {
        configurable: true,
        get: () => wifiResults._html || '',
        set: html => {
            wifiResults._html = html;
            wifiChildren = [];
            for (const match of html.matchAll(
                /<button class="([^"]+)" data-ssid="([^"]*)"(?: data-security="([^"]*)")?/g
            )) {
                wifiChildren.push(button(match[1], {
                    ssid: match[2], security: match[3] || ''
                }));
            }
        }
    });
    wifiResults.querySelectorAll = selector => wifiChildren.filter(child =>
        selector === '.wifi-network' ? child.className === 'wifi-network' :
        selector === '.wifi-wpa2' ? child.className.includes('wifi-wpa2') : false
    );
    Object.defineProperty(content, 'innerHTML', {
        configurable: true,
        get: () => content._html || '',
        set: html => {
            content._html = html;
            children = [];
            for (const match of html.matchAll(
                /<button class="([^"]+)" data-ssid="([^"]*)" data-security="([^"]*)"/g
            )) {
                const b = button(match[1], { ssid: match[2], security: match[3] });
                children.push(b);
            }
            for (const match of html.matchAll(
                /<button class="([^"]+)" id="([^"]+)"/g
            )) {
                const b = button(match[1], {});
                b.id = match[2];
                elements.set(b.id, b);
            }
            for (const match of html.matchAll(
                /<(form|input|select|div)\b[^>]*\bid="(wifi-manual[^"]*)"[^>]*>/g
            )) {
                const control = element(match[2]);
                control.type = (match[0].match(/\btype="([^"]*)"/) || [])[1] || '';
                control.required = /\brequired\b/.test(match[0]);
                if (match[1] === 'select') {
                    const options = html.slice(match.index).split('</select>')[0];
                    control.value = (options.match(/<option value="([^"]*)"/) || [])[1] || '';
                }
                elements.set(control.id, control);
            }
            if (html.includes('id="wifi-results"')) elements.set('wifi-results', wifiResults);
        }
    });
    content.querySelectorAll = selector => selector === '.wifi-network' || selector === '.wifi-wpa2' ?
        wifiResults.querySelectorAll(selector) : children.filter(() => false);
    elements.set('content', content);
    elements.set('nav', nav);
    elements.set('body', body);
    for (const id of ['toast', 'page-title', 'page-subtitle', 'auth-control', 'reboot',
        'theme', 'menu', 'update-available']) elements.set(id, element(id));
    const document = {
        body,
        querySelector: selector => selector.startsWith('#') ? elements.get(selector.slice(1)) || null : null,
        querySelectorAll: selector => content.querySelectorAll(selector),
        createElement: tag => element(tag),
        addEventListener() {}
    };
    const context = {
        console, document, window: { addEventListener() {} },
        location: { pathname: '/network', hash: '' }, history: { pushState() {}, replaceState() {} },
        localStorage: storage(), sessionStorage: storage(), URL: {},
        setTimeout: () => 1, clearTimeout() {}, prompt: () => 'password123',
        fetch: () => new Promise(() => {})
    };
    vm.createContext(context);
    vm.runInContext(fs.readFileSync('web/js/app.js', 'utf8'), context, { filename: 'app.js' });
    const requests = [];
    let scans = 0;
    context.api = async path => {
        if (path === '/network') return { state: 'connected', connectivity: 'healthy', signal: 80 };
        if (path === '/network/wifi/scan') { scans++; return { networks: [
            { ssid: 'Transition', security: 'wpa3-transition', capabilities: 'WPA2-PSK, WPA3-SAE', wpa2_attempt: true, signal: 80 },
            { ssid: 'WPA3 only', security: 'wpa3-only', capabilities: 'WPA3-SAE', wpa2_attempt: false, signal: 70 },
            { ssid: 'Open', security: 'open', capabilities: 'open', wpa2_attempt: false, signal: 60 }
        ] }; }
        throw new Error(`unexpected API path ${path}`);
    };
    context.post = async (path, data) => { requests.push({ path, data }); };
    await context.networkPage();
    const manual = elements.get('wifi-manual-form');
    const ssid = elements.get('wifi-manual-ssid');
    const security = elements.get('wifi-manual-security');
    const password = elements.get('wifi-manual-password');
    assert.ok(manual && typeof manual.onsubmit === 'function',
        'the Network page must offer manual connection without scan results');
    assert.ok(ssid.required, 'manual network name must be required');
    assert.strictEqual(security.value, 'wpa2');
    assert.strictEqual(password.type, 'password', 'manual passwords must be masked');
    assert.ok(password.required);
    assert.ok(content.innerHTML.includes('id="wifi-manual-connect" type="submit"'),
        'the form must support submitting with the keyboard');
    ssid.value = ' Hidden café <&> ';
    password.value = 'password123';
    let prevented = false;
    await manual.onsubmit({ preventDefault() { prevented = true; } });
    assert.ok(prevented, 'manual submit must not navigate away');
    assert.strictEqual(scans, 0, 'manual connection must not depend on scanning');
    assert.strictEqual(JSON.stringify(requests), JSON.stringify([{
        path: '/network/wifi/connect',
        data: { ssid: ' Hidden café <&> ', password: 'password123', security: 'wpa2' }
    }]), 'manual SSIDs must reach the API exactly as entered');
    security.value = 'open';
    security.onchange();
    assert.strictEqual(password.value, '', 'selecting Open must clear the old password');
    assert.strictEqual(password.required, false);
    assert.strictEqual(password.disabled, true);
    assert.strictEqual(elements.get('wifi-manual-password-field').hidden, true);
    ssid.value = 'HiddenOpen';
    password.value = 'stale-password';
    await manual.onsubmit({ preventDefault() {} });
    assert.strictEqual(JSON.stringify(requests[1]), JSON.stringify({
        path: '/network/wifi/connect',
        data: { ssid: 'HiddenOpen', password: '', security: 'open' }
    }), 'Open must not submit a stale password');
    security.value = 'wpa2';
    security.onchange();
    assert.strictEqual(password.required, true);
    assert.strictEqual(password.disabled, false);
    assert.strictEqual(elements.get('wifi-manual-password-field').hidden, false);
    requests.length = 0;
    await elements.get('wifi-scan').onclick();
    const cards = content.querySelectorAll('.wifi-network');
    assert.strictEqual(cards.length, 3);
    await cards[0].onclick();
    await cards[1].onclick();
    assert.deepStrictEqual(requests, [],
        'unsupported scan security labels must not reach the connect API');
    await content.querySelectorAll('.wifi-wpa2')[0].onclick();
    assert.strictEqual(JSON.stringify(requests), JSON.stringify([{
        path: '/network/wifi/connect', data: { ssid: 'Transition', password: 'password123', security: 'wpa2' }
    }]));
    await cards[2].onclick();
    assert.strictEqual(requests[1].data.security, 'open');
}

async function testRecoveryScanUi() {
    const elements = new Map();
    const box = element('recovery-wifi-list');
    elements.set('recovery-wifi-list', box);
    for (const id of [
        'recovery-ssid', 'recovery-security', 'recovery-password',
        'recovery-status', 'recovery-connect', 'recovery-scan', 'setup-error',
        'setup-ssid', 'setup-security', 'setup-password', 'password-field',
        'scan-wifi', 'setup-back', 'setup-next', 'step-count', 'setup-actions',
        'force-vendor-import', 'show-password', 'setup-volume', 'volume-output',
        'setup-sensitivity', 'sensitivity-output', 'setup-hostname',
        'hostname-preview', 'setup-ha-voice', 'setup-telemetry', 'setup-crash-reports'
    ]) elements.set(id, element(id));
    const document = {
        querySelector: selector => selector.startsWith('#') ? elements.get(selector.slice(1)) || null : null,
        querySelectorAll: () => [],
        createElement: tag => element(tag),
        addEventListener() {}
    };
    const requests = [];
    const context = {
        console, document, window: {}, location: { replace() {} },
        sessionStorage: storage(), setTimeout() {}, clearTimeout() {},
        fetch: async (url) => {
            requests.push(url);
            const data = url.endsWith('/config') ? { csrf_token: 'test', bootstrap_required: true } :
                { networks: [
                    { ssid: 'RecoveryNet', security: 'wpa2', capabilities: 'WPA2-PSK', signal: 70 }
                ] };
            return { ok: true, json: async () => ({ ok: true, data }) };
        }
    };
    vm.createContext(context);
    vm.runInContext(fs.readFileSync('web/js/setup.js', 'utf8'), context, { filename: 'setup.js' });
    await Promise.resolve();
    await vm.runInContext('recoveryScan()', context);
    assert.ok(requests.includes('/api/v1/network/wifi/scan'),
        'the recovery landing must scan through the shared Wi-Fi scan route');
    assert.ok(box.innerHTML.includes('RecoveryNet'),
        'recovery scan results must render as selectable options');
}

async function testFirmwareAcceptThenReboot() {
    const elements = new Map();
    for (const id of [
        'wifi-list', 'setup-ssid', 'setup-security', 'setup-password', 'password-field', 'setup-error',
        'scan-wifi', 'setup-back', 'setup-next', 'step-count', 'setup-actions', 'vendor-firmware-state',
        'vendor-firmware-title', 'vendor-firmware-detail', 'force-vendor-import', 'show-password',
        'setup-volume', 'volume-output', 'setup-sensitivity', 'sensitivity-output', 'setup-hostname',
        'hostname-preview', 'setup-ha-voice', 'setup-telemetry'
    ]) elements.set(id, element(id));
    const document = {
        querySelector: selector => selector.startsWith('#') ? elements.get(selector.slice(1)) || null : null,
        querySelectorAll: () => [], createElement: tag => element(tag), addEventListener() {}
    };
    const requests = [];
    let confirmed = true;
    const context = {
        console, document, window: {}, location: { replace() {} },
        sessionStorage: storage(), setTimeout() {}, clearTimeout() {},
        confirm: () => confirmed,
        fetch: async (url, opt = {}) => {
            requests.push({ url, method: opt.method || 'GET', headers: opt.headers || {}, body: opt.body });
            const data = url.endsWith('/config') ? { csrf_token: 'test', bootstrap_required: true } : { accepted: true };
            return { ok: true, json: async () => ({ ok: true, data }) };
        }
    };
    vm.createContext(context);
    vm.runInContext(fs.readFileSync('web/js/setup.js', 'utf8'), context, { filename: 'setup.js' });
    await Promise.resolve();
    vm.runInContext(`renderFirmware({backend:'linux',wlan0_registered:false,vendor_firmware:{state:'failed',
        verification:'none',source_layout:'etc/firmware',error:'VENDOR_IMPORT_UNKNOWN_COMPATIBLE_SET',force_next_boot:false}})`, context);
    const button = elements.get('force-vendor-import');
    assert.strictEqual(button.textContent, 'Accept device firmware');
    await button.onclick();
    assert.strictEqual(elements.get('vendor-firmware-title').textContent, 'Device firmware accepted');
    assert.strictEqual(button.textContent, 'Reboot now');
    assert.strictEqual(button.disabled, false, 'accepted state must offer an actionable reboot');
    assert.ok(elements.get('vendor-firmware-detail').textContent.includes('adb forward tcp:18080 tcp:8080'));

    confirmed = false;
    const before = requests.length;
    await button.onclick();
    assert.strictEqual(requests.length, before, 'cancelled confirmation must not reboot');

    confirmed = true;
    await button.onclick();
    const reboot = requests.filter(r => r.url === '/api/v1/system/reboot');
    assert.strictEqual(reboot.length, 1);
    assert.strictEqual(reboot[0].method, 'POST');
    assert.strictEqual(reboot[0].headers['X-LibreEcho-Confirm'], 'confirm-device-action');
    assert.strictEqual(reboot[0].headers['X-LibreEcho-CSRF'], 'test');
    assert.strictEqual(button.textContent, 'Rebooting…');
    assert.strictEqual(button.disabled, true);
    await button.onclick();
    assert.strictEqual(requests.filter(r => r.url === '/api/v1/system/reboot').length, 1,
        'reboot must be requested at most once');
}

(async () => {
    await testSetupUi();
    await testFirmwareAcceptThenReboot();
    await testNetworkUi();
    await testRecoveryScanUi();
    console.log('Wi-Fi security interaction regression: ok');
})().catch(error => {
    console.error(error.stack || error);
    process.exitCode = 1;
});
