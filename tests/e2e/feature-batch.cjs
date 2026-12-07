'use strict';

/*
 * Real-browser acceptance tests for the 0.14 feature batch.
 *
 * These run the SHIPPED page scripts (web/js/app.js and its siblings) in a real
 * Chromium, against the production mock web backend, and drive every control
 * through its actual on-page event handler. That is deliberately different from
 * tests/test_feature_batch_ui.js, which evaluates the same source under a Node
 * DOM shim and calls handlers directly: a shim call cannot see a control that
 * the browser renders disabled, or a handler that was never bound after a
 * re-render or a full page load.
 *
 * Covered here:
 *   - the page's real script list actually loads and executes (not a shim);
 *   - LED idle/sleep controls save, across the initial load and re-renders;
 *   - the USB .opus Play button appears only when the image advertises the
 *     decoder, from the real listing DOM;
 *   - the removed recent-voice history is neither rendered nor requested;
 *   - the owner-prepared recovery password: shown once, escaped, never cached
 *     or persisted to browser storage;
 *   - the login-only setup path: a configured owner is routed to sign-in, and
 *     the one-time account step is never reopened.
 *
 * Browser resolution: the CI job installs Playwright with its own browser. On a
 * host without it (like a dev box that only has system Chrome) the launch falls
 * back to channel "chrome" and then an explicit executable.
 */

const assert = require('node:assert/strict');
const { chromium } = require('playwright');

const baseURL = (process.env.LIBREECHO_E2E_URL || 'http://127.0.0.1:18083').replace(/\/+$/, '');
const authURL = (process.env.LIBREECHO_E2E_AUTH_URL || '').replace(/\/+$/, '');
const authUser = process.env.LIBREECHO_E2E_AUTH_USER || 'recovery-owner';
const authPass = process.env.LIBREECHO_E2E_AUTH_PASSWORD || 'recovery-password-123';

const failures = [];
function check(ok, message) {
  if (ok) {
    console.log('  ok: ' + message);
  } else {
    failures.push(message);
    console.error('  FAIL: ' + message);
  }
  return ok;
}
function checkEqual(actual, expected, message) {
  return check(actual === expected, `${message} (expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)})`);
}

async function launchBrowser() {
  const attempts = [
    ['bundled', {}],
    ['channel-chrome', { channel: 'chrome' }],
    ['explicit-chrome', { executablePath: process.env.LIBREECHO_CHROME || '/usr/bin/google-chrome' }],
  ];
  let lastError = null;
  for (const [name, options] of attempts) {
    try {
      const browser = await chromium.launch(options);
      console.log(`browser: chromium (${name})`);
      return browser;
    } catch (error) {
      lastError = error;
    }
  }
  throw new Error(`no Chromium could be launched: ${lastError && lastError.message}`);
}

function recordRequests(page) {
  const requests = [];
  page.on('request', request => {
    const url = request.url();
    const at = url.indexOf('/api/v1/');
    if (at < 0) return;
    /* Store the API-relative path (/led/idle), matching the path literals the
       checks below pass to calls()/lastBody(). */
    requests.push({ method: request.method(), path: url.slice(at + '/api/v1'.length), body: request.postData(), headers: request.headers() });
  });
  return requests;
}
function calls(requests, path, method) {
  return requests.filter(r => r.path === path && (!method || r.method === method));
}
function lastBody(requests, path, method) {
  const found = calls(requests, path, method);
  return found.length ? found[found.length - 1].body : null;
}
function envelope(data) {
  return JSON.stringify({ ok: true, data, error: null });
}
async function routeJson(page, glob, handler) {
  await page.route(glob, async route => {
    const result = await handler(route);
    if (result === undefined || result === null) return route.continue();
    await route.fulfill({ contentType: 'application/json', body: JSON.stringify({ ok: true, data: result, error: null }) });
  });
}
/* The menu lists five sections; the other pages are tabs inside them. Open a
   page the way a person does: its section in the menu, then its tab. */
async function openPage(page, name) {
  const section = await page.evaluate(n => pageSection(n), name);
  const item = page.locator('#nav .nav-item').getByText(section, { exact: true });
  await item.waitFor({ state: 'visible', timeout: 5000 });
  await item.click();
  /* A section reopens on its last tab, so pick the tab whenever there is one. */
  const tab = page.locator('#page-tabs .tab').getByText(name, { exact: true });
  if (section !== name) await tab.waitFor({ state: 'visible', timeout: 5000 });
  if (await tab.count()) await tab.click();
}

async function waitForPage(page, title) {
  await page.waitForFunction(expected => {
    const heading = document.querySelector('#page-title');
    const content = document.querySelector('#content');
    return heading && heading.textContent.trim() === expected &&
      content && content.textContent.trim().length > 0 &&
      !content.querySelector('.loading');
  }, title, { timeout: 10000 });
}
function serverGet(path) {
  return `${baseURL}${path}`;
}

/* -------------------------------------------------------------- case: scripts */

async function caseRealPageScriptList(browser) {
  const context = await browser.newContext();
  const page = await context.newPage();
  const failed = [];
  page.on('pageerror', error => failed.push(`pageerror: ${error.message}`));
  page.on('response', response => {
    const type = response.request().resourceType();
    if (response.status() >= 400 && ['document', 'script', 'stylesheet'].includes(type)) {
      failed.push(`${response.status()} ${type}: ${response.url()}`);
    }
  });
  await page.goto(`${baseURL}/`);
  await waitForPage(page, 'Overview');

  const loaded = await page.evaluate(() =>
    Array.from(document.querySelectorAll('script[src]')).map(s => s.getAttribute('src')));
  for (const expected of ['/js/app.js', '/js/bluetooth.js', '/js/integrations-ui.js', '/js/privacy-ui.js']) {
    check(loaded.some(src => src.startsWith(expected)), `page loads the real ${expected}`);
  }

  const indexHtml = await (await context.request.get(`${baseURL}/`)).text();
  const declared = Array.from(indexHtml.matchAll(/<script[^>]+src="([^"]+)"/g)).map(m => m[1]);
  check(declared.length >= 4, `index.html declares the shipped script list (${declared.length} scripts)`);
  for (const src of declared) {
    const resource = await page.evaluate(url => {
      const entry = performance.getEntriesByType('resource').find(r => new URL(r.name).pathname === new URL(url, location.origin).pathname);
      return entry ? { loaded: true, size: entry.transferSize } : { loaded: false };
    }, src);
    check(resource.loaded, `declared script ${src} was fetched by the browser`);
  }

  const globals = await page.evaluate(() => ({
    ledPage: typeof window.ledPage,
    simRun: typeof window.simRun,
    recoveryPanel: typeof window.recoveryPanel,
  }));
  checkEqual(globals.ledPage, 'function', 'the real app.js executed (ledPage is defined)');
  checkEqual(globals.simRun, 'function', 'the real app.js executed (simRun is defined)');
  checkEqual(globals.recoveryPanel, 'function', 'the real app.js executed (recoveryPanel is defined)');
  check(failed.length === 0, `no page errors or failed script loads (${failed.join('; ')})`);
  await context.close();
}

/* ---------------------------------------------------------- case: LED controls */

async function caseLedSave(browser) {
  const context = await browser.newContext();
  const page = await context.newPage();
  const requests = recordRequests(page);
  await page.goto(`${baseURL}/led-buttons`);
  await waitForPage(page, 'LED & Buttons');

  check(await page.locator('#led-idle-mode').count() === 1, 'LED page renders the idle-behaviour control');
  check(await page.locator('#dnd-ring').count() === 1, 'LED page renders the do-not-disturb ring choice');
  check(await page.locator('#dnd-brightness').count() === 1, 'do not disturb exposes the quiet brightness');
  check(await page.locator('#led-sleep-mode').count() === 0 && await page.locator('#night-start').count() === 0,
    'the separate sleep light and night mode controls are gone');

  /* Idle behaviour: edit then save through the real button. If the control is
     not made usable by the edit this fails here — there is no force-enable or
     direct handler invocation to hide a disabled Save button. */
  await page.selectOption('#led-idle-mode', 'always');
  if (check(await page.isEnabled('#save-led-idle'), 'editing idle behaviour enables its Save button (real browser click)')) {
    /* Wait for the answer before clicking: a fast daemon can answer before a
       listener added after the click is in place. */
    await Promise.all([page.waitForResponse(r => r.url().includes('/api/v1/led/idle') && r.request().method() === 'PUT', { timeout: 5000 }), page.click('#save-led-idle')]);
    checkEqual(lastBody(requests, '/led/idle', 'PUT'), JSON.stringify({ mode: 'always', auto_off_minutes: 0 }), 'saving idle behaviour PUTs the mode and auto-off time');
    const led = await (await context.request.get(serverGet('/api/v1/led'))).json();
    checkEqual(led.data.idle_mode, 'always', 'the device reflects the saved idle mode');
  }

  /* Do not disturb. Toggles are styled checkboxes (the input itself is
     visually hidden), so a user clicks the visible switch next to them. */
  await page.click('#dnd-schedule + .switch');
  check(await page.isChecked('#dnd-schedule'), 'the do-not-disturb schedule toggle responds to a real click');
  await page.fill('#dnd-start', '21:30');
  await page.selectOption('#dnd-ring', 'night_light');
  await page.fill('#dnd-brightness', '4');
  if (check(await page.isEnabled('#save-dnd'), 'editing do not disturb enables its Save button (real browser click)')) {
    /* Wait and click together: a fast mock answers before a later waitForResponse starts. */
    await Promise.all([
      page.waitForResponse(r => r.url().includes('/api/v1/dnd') && r.request().method() === 'PUT', { timeout: 5000 }),
      page.click('#save-dnd')]);
    checkEqual(lastBody(requests, '/dnd', 'PUT'),
      JSON.stringify({ schedule: true, start_minute: 1290, ring: 'night_light', quiet_brightness: 4 }),
      'saving do not disturb PUTs only the changed settings');
    const dnd = await (await context.request.get(serverGet('/api/v1/dnd'))).json();
    check(dnd.data.schedule === true && dnd.data.start_minute === 1290 && dnd.data.ring === 'night_light' && dnd.data.quiet_brightness === 4,
      'the device reflects the saved do-not-disturb settings');
  }

  /* Re-render and full reload must re-bind the same real handlers. */
  await openPage(page, 'Audio');
  await waitForPage(page, 'Audio');
  await openPage(page, 'LED & Buttons');
  await waitForPage(page, 'LED & Buttons');
  check(await page.evaluate(() => typeof document.querySelector('#save-dnd').onclick === 'function'),
    'the do-not-disturb Save handler is re-bound after an SPA re-render');
  await page.reload();
  await waitForPage(page, 'LED & Buttons');
  check(await page.evaluate(() => typeof document.querySelector('#save-led-idle').onclick === 'function' &&
    typeof document.querySelector('#save-dnd').onclick === 'function'),
    'both Save handlers are bound after a full page reload');
  await context.close();
}

/* -------------------------------------------------------- case: USB capability */

async function caseUsbCapability(browser) {
  const context = await browser.newContext();
  const page = await context.newPage();
  let formats = ['mp3', 'opus'];
  const requests = recordRequests(page);
  await routeJson(page, '**/api/v1/system/features', () => ({
    simulation: false, https: false, usb_role_supported: true, usb_host: true,
    acoustic_events: false, acoustic_events_available: false,
  }));
  await routeJson(page, '**/api/v1/storage/usb**', () => ({
    present: true, mounted: true, device: 'sda', partition: 'sda1', filesystem: 'vfat',
    size_bytes: 1000, used_bytes: 100, free_bytes: 900, rel_path: '', playable_formats: formats,
    entries: [
      { name: 'song.mp3', directory: false, size_bytes: 10 },
      { name: 'clip.opus', directory: false, size_bytes: 20 },
    ],
  }));
  await page.route('**/api/v1/storage/usb/play', route => route.fulfill({ contentType: 'application/json', body: envelope({ playing: true }) }));

  await page.goto(`${baseURL}/system`);
  await waitForPage(page, 'System');
  await page.waitForSelector('#usb-storage .usb-list', { timeout: 8000 });
  let html = await page.locator('#usb-storage').innerHTML();
  check(/clip\.opus[\s\S]{0,120}usb-play|usb-play[\s\S]{0,120}clip\.opus/.test(html), 'with Opus advertised, a .opus file gets a Play button');
  check(html.includes('MP3, OPUS'), 'the playable-formats line advertises MP3 and OPUS');
  await Promise.all([page.waitForResponse(r => r.url().includes('/api/v1/storage/usb/play'), { timeout: 5000 }), page.click('#usb-storage .usb-play[data-rel="clip.opus"]')]);
  checkEqual(lastBody(requests, '/storage/usb/play', 'POST'), JSON.stringify({ path: 'clip.opus' }),
    'the Play button POSTs the confined relative path');

  /* Re-render with the decoder absent: .opus is listed but not playable. */
  formats = ['mp3'];
  await openPage(page, 'Overview');
  await waitForPage(page, 'Overview');
  await openPage(page, 'System');
  await waitForPage(page, 'System');
  await page.waitForSelector('#usb-storage .usb-list', { timeout: 8000 });
  html = await page.locator('#usb-storage').innerHTML();
  check(/song\.mp3[\s\S]{0,120}usb-play|usb-play[\s\S]{0,120}song\.mp3/.test(html), 'mp3 still offers Play without an Opus decoder');
  check(!/clip\.opus[\s\S]{0,120}usb-play/.test(html), 'without Opus advertised, .opus offers no Play');
  check(html.includes('Opus decode is not available on this image'), 'the .opus file explains why it is not playable');
  await context.close();
}

/* ------------------------------------------------------------ case: voice history */

/* The on-device assistant kept the recent-voice history. Both are gone, so
   the Simulation page must not render the panel or ask for the history. */
async function caseVoiceHistory(browser) {
  const context = await browser.newContext();
  const page = await context.newPage();
  const requests = recordRequests(page);
  await routeJson(page, '**/api/v1/system/features', () => ({
    simulation: true, https: false, usb_role_supported: false, usb_host: false,
    acoustic_events: false, acoustic_events_available: false,
  }));
  await page.goto(`${baseURL}/simulation`);
  await waitForPage(page, 'Simulation');
  await page.waitForTimeout(1200);
  checkEqual(await page.locator('#voice-history').count(), 0, 'the recent-voice panel is not rendered');
  checkEqual(await page.locator('#voice-clear').count(), 0, 'there is no Clear control for a history that no longer exists');
  checkEqual(await page.evaluate(() => typeof window.voiceHistoryPanel), 'undefined', 'the recent-voice renderer is not shipped');
  checkEqual(calls(requests, '/assistant/history', 'GET').length, 0, 'the removed history endpoint is never requested');
  await context.close();
}

/* --------------------------------------------------- case: recovery password */

async function caseRecoverySecret(browser) {
  const context = await browser.newContext();
  const page = await context.newPage();
  await routeJson(page, '**/api/v1/network/recovery/prepare', () => ({
    ssid: 'LibreEcho-<Setup>', psk: 'abc<X>def',
  }));

  await page.goto(`${baseURL}/network`);
  await waitForPage(page, 'Network');
  const before = await page.evaluate(() => JSON.stringify([Object.entries(localStorage), Object.entries(sessionStorage)]));
  check(await page.evaluate(() => document.querySelector('#recovery-secret').hidden), 'the secret region starts hidden');

  /* Wait for the prepare response itself rather than racing the click. */
  const [prepareResponse] = await Promise.all([
    page.waitForResponse(r => r.url().includes('/api/v1/network/recovery/prepare')),
    page.click('#recovery-prepare'),
  ]);
  await prepareResponse.finished().catch(() => {});
  const secret = await page.evaluate(() => {
    const box = document.querySelector('#recovery-secret');
    return { hidden: box.hidden, text: box.textContent, hasElement: !!box.querySelector('x') };
  });
  check(!secret.hidden, 'the recovery secret is revealed only after the explicit Prepare action');
  check(secret.text.includes('LibreEcho-<Setup>') && !secret.hasElement, 'the prepared SSID is rendered as escaped text');
  check(secret.text.includes('abc<X>def'), 'the recovery password is shown as text, not injected markup');
  check(secret.text.includes('shown only once'), 'the secret is labelled as shown only once');
  /* route.fulfill serves the mocked body above, so the real Cache-Control
     header is verified against the device itself: context.request bypasses
     page routing. */
  const config = await (await context.request.get(serverGet('/api/v1/config'))).json();
  const directPrepare = await context.request.post(serverGet('/api/v1/network/recovery/prepare'), {
    headers: { 'X-LibreEcho-CSRF': config.data.csrf_token, 'Content-Type': 'application/json' },
    data: '{}',
  });
  const header = (await directPrepare.headers())['cache-control'] || '';
  check(/no-store/.test(header), `the device marks the prepare response Cache-Control: no-store (got ${JSON.stringify(header)})`);

  const after = await page.evaluate(() => JSON.stringify([Object.entries(localStorage), Object.entries(sessionStorage)]));
  checkEqual(after, before, 'preparing the secret writes nothing to localStorage or sessionStorage');
  check(!after.includes('abc<X>def') && !after.includes('abc&lt;X&gt;def'), 'the recovery password never reaches browser storage');
  await context.close();
}

/* -------------------------------------- case: recovery settings save (extra) */

async function caseRecoverySave(browser) {
  const context = await browser.newContext();
  const page = await context.newPage();
  const requests = recordRequests(page);
  await page.goto(`${baseURL}/network`);
  await waitForPage(page, 'Network');
  check(await page.locator('#save-recovery').count() === 1, 'the Network page renders the recovery settings Save control');
  const recoveryControls = await page.evaluate(() => ({
    enabled: document.querySelector('#recovery-enabled').checked,
    auto_enabled: document.querySelector('#recovery-auto').checked,
  }));
  await page.fill('#recovery-timeout', '300');
  if (check(await page.isEnabled('#save-recovery'), 'editing the recovery timeout enables its Save button (real browser click)')) {
    await Promise.all([page.waitForResponse(r => r.url().includes('/api/v1/network/recovery') && r.request().method() === 'PUT', { timeout: 5000 }), page.click('#save-recovery')]);
    checkEqual(lastBody(requests, '/network/recovery', 'PUT'),
      JSON.stringify({ enabled: recoveryControls.enabled, auto_enabled: recoveryControls.auto_enabled, timeout_seconds: 300 }),
      'saving recovery PUTs the control states with the timeout');
  }
  await context.close();
}

/* --------------------------------------------------- case: login-only setup */

async function caseLoginOnlySetup(browser) {
  if (!authURL) {
    check(false, 'LIBREECHO_E2E_AUTH_URL is required to verify the login-only setup path');
    return;
  }
  const context = await browser.newContext();
  const page = await context.newPage();
  const requests = recordRequests(page);
  await page.goto(`${authURL}/setup.html?recovery=1`);
  await page.waitForSelector('#recovery-login.active', { timeout: 8000 });

  const state = await page.evaluate(() => {
    /* The shipped setup.html has no #step0 id: the account step is the first
       .setup-page section carrying data-step="0". */
    const wizard = document.querySelector('.setup-page[data-step="0"]');
    const actions = document.querySelector('#setup-actions');
    return {
      wizardFound: !!wizard,
      step0Active: wizard ? wizard.classList.contains('active') : null,
      step0Hidden: wizard ? wizard.hidden : null,
      actionsHidden: actions ? actions.hidden : null,
      bodyText: document.body.innerText,
    };
  });
  check(state.wizardFound, 'the one-time account step exists in the shipped setup page');
  checkEqual(state.step0Active, false, 'a configured device never activates the one-time account step');
  checkEqual(state.step0Hidden, true, 'the one-time account step is hidden on the recovery landing');
  check(state.actionsHidden === true, 'the setup wizard footer is hidden on the recovery landing');
  check(!state.bodyText.includes('Create your local account') && !state.bodyText.includes('Create your first local account'),
    'no account-creation copy is shown to a configured device');
  checkEqual(calls(requests, '/auth/bootstrap', 'POST').length, 0, 'the recovery landing never calls account creation');

  await page.fill('#recovery-username', authUser);
  await page.fill('#recovery-password', authPass);
  await page.click('#recovery-signin');
  await page.waitForSelector('#recovery-network.active', { timeout: 8000 });
  check(await page.evaluate(() => document.querySelector('#recovery-login').hidden), 'the sign-in page is hidden after signing in');
  checkEqual(calls(requests, '/auth/login', 'POST').length, 1, 'sign-in POSTs the login endpoint');
  checkEqual(calls(requests, '/auth/bootstrap', 'POST').length, 0, 'signing in never creates an account');
  check(calls(requests, '/network/wifi/scan', 'GET').length >= 1, 'the signed-in owner reaches the Wi-Fi-only recovery page');

  /* A plain configured visit routes to the login page, never to setup. */
  const second = await context.newPage();
  const secondRequests = recordRequests(second);
  await second.goto(`${authURL}/`);
  await second.waitForSelector('#login-form', { timeout: 8000 });
  check(new URL(second.url()).pathname === '/login', 'a plain configured visit is routed to /login');
  checkEqual(calls(secondRequests, '/auth/bootstrap', 'POST').length, 0, 'the login route never offers account creation');
  const loginText = await second.locator('body').innerText();
  check(!loginText.includes('Create your first local account'), 'the login page shows no bootstrap account form');
  await context.close();
}

/* Regression (Codex review on 5660cc2): a stale sessionStorage token used to
   skip recovery sign-in by truthiness alone. It is now validated against
   /api/v1/auth; an expired session lands on sign-in with the token cleared. */
async function caseRecoveryExpiredSession(browser) {
  if (!authURL) {
    check(false, 'LIBREECHO_E2E_AUTH_URL is required to verify the expired recovery session');
    return;
  }
  const context = await browser.newContext();
  const page = await context.newPage();
  const requests = recordRequests(page);
  await page.goto(`${authURL}/login`);
  await page.evaluate(() => sessionStorage.setItem('libreecho-token', 'expired-e2e-token'));
  await page.goto(`${authURL}/setup.html?recovery=1`);
  await page.waitForSelector('#recovery-login.active', { timeout: 8000 });
  check(calls(requests, '/auth', 'GET').length >= 1, 'an expired recovery token is validated against /auth');
  checkEqual(await page.evaluate(() => sessionStorage.getItem('libreecho-token')), null,
    'the expired recovery token is cleared from sessionStorage');
  checkEqual(calls(requests, '/network/wifi/scan', 'GET').length, 0,
    'the expired session never reaches the Wi-Fi scan');
  check(await page.evaluate(() => document.querySelector('#recovery-network').hidden),
    'the Wi-Fi page stays hidden for the expired session');
  await context.close();
}

/* ------------------------------------------------------------------- main */

async function main() {
  console.log(`feature-batch browser e2e against ${baseURL}`);
  const browser = await launchBrowser();
  const cases = [
    ['real page script list executes', caseRealPageScriptList],
    ['LED idle/sleep controls save', caseLedSave],
    ['USB .opus capability button', caseUsbCapability],
    ['recent voice history is removed', caseVoiceHistory],
    ['recovery owner prepare no-store / no storage', caseRecoverySecret],
    ['recovery settings save is usable', caseRecoverySave],
    ['login-only setup never reopens bootstrap', caseLoginOnlySetup],
    ['recovery expired session returns to sign-in', caseRecoveryExpiredSession],
  ];
  for (const [name, run] of cases) {
    console.log('case: ' + name);
    try {
      await run(browser);
    } catch (error) {
      failures.push(`${name}: ${error && error.message ? error.message : error}`);
      console.error(`  FAIL: ${name} threw: ${error && error.stack ? error.stack : error}`);
    }
  }
  await browser.close();
  if (failures.length) {
    console.error(`\nfeature-batch browser e2e: ${failures.length} check(s) failed`);
    for (const failure of failures) console.error(' - ' + failure);
    process.exit(1);
  }
  console.log('\nfeature-batch browser e2e: ok');
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
