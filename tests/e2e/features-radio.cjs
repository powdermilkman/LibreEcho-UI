'use strict';
/*
 * Browser verification for the System > Features toggle, the feature-gated
 * Simulation nav entry, and the Home Assistant page's kept cards.
 *
 * The first pass refuses /system/features to check the graceful-degradation
 * path; the rest supplies responses with page.route().
 */
const assert = require('node:assert/strict');
const { chromium } = require('playwright');

const baseURL = process.env.LIBREECHO_E2E_URL || 'http://127.0.0.1:18083';
const checks = [];
function pass(name) { checks.push(name); console.log('  ok  ' + name); }

function captureBrowserFailures(page) {
  const failures = [];
  page.on('pageerror', e => failures.push(`pageerror: ${e.message}`));
  page.on('console', m => {
    if (m.type() !== 'error') return;
    const text = m.text();
    if (/^Failed to load resource: the server responded with a status of \d+/.test(text)) return;
    failures.push(`console.error: ${text}`);
  });
  return failures;
}

async function waitForPage(page, title) {
  await page.waitForFunction(expected => {
    const h = document.querySelector('#page-title'), c = document.querySelector('#content');
    return h && h.textContent.trim() === expected && c && c.textContent.trim().length > 0 && !c.querySelector('.loading');
  }, title, { timeout: 8000 });
}

// The real checkbox is visually hidden (.toggle-input is opacity:0 /
// pointer-events:none); the label is what a person clicks.
async function flip(locator) {
  await locator.evaluate(el => el.closest('label').click());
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

async function navNames(page) {
  return page.evaluate(() => navItems().map(([n]) => n));
}

const INTEGRATION_CARDS = ['Voice Assistants', 'Home Assistant', 'Local REST API',
  'Bluetooth audio', 'Sendspin (Music Assistant)'];

async function main() {
  const browser = await chromium.launch();
  const context = await browser.newContext({ baseURL });
  const page = await context.newPage();
  const failures = captureBrowserFailures(page);

  /*
   * Pass 1 covers the older-image case: an interface newer than the firmware
   * it is talking to. It used to rely on the endpoints genuinely not existing,
   * which stopped being true once the device grew them -- the assertions then
   * described nothing and the suite failed. Refuse them explicitly instead, so
   * the case survives the endpoints being implemented.
   */
  await page.route('**/api/v1/system/features', route =>
    route.fulfill({ status: 404, contentType: 'application/json',
      body: JSON.stringify({ ok: false, data: null,
        error: { code: 'not_found', message: 'Not supported' } }) }));
  await page.goto('/');
  await waitForPage(page, 'Overview');
  assert.ok(!(await navNames(page)).includes('Simulation'),
    'Simulation must be hidden when the feature endpoint is unavailable');
  pass('endpoint unavailable: Simulation nav entry hidden, page still loads');

  await openPage(page, 'System');
  await waitForPage(page, 'System');
  const featuresPanel = page.locator('.setting-panel', { has: page.getByRole('heading', { name: 'Features' }) });
  await featuresPanel.waitFor({ timeout: 5000 });
  assert.match(await featuresPanel.innerText(), /Not supported/);
  assert.equal(await page.locator('#feature-simulation').count(), 0);
  pass('endpoint unavailable: Features panel explains rather than throwing');

  await openPage(page, 'Home Assistant');
  await waitForPage(page, 'Home Assistant');
  assert.equal(await page.locator('.radio-stations').count(), 0);
  pass('integrations: the internet radio station list is gone');

  await page.goto('/simulation');
  await waitForPage(page, 'Overview');
  assert.equal(new URL(page.url()).pathname, '/overview', 'the unreachable route is replaced');
  pass('direct /simulation route falls back to Overview and rewrites the URL');

  await page.unroute('**/api/v1/system/features');

  // ---- Pass 2: supply the endpoint -----------------------------------
  const backend = { simulation: false };
  const puts = { features: [] };

  await page.route('**/api/v1/system/features', async route => {
    const req = route.request();
    if (req.method() === 'PUT') {
      const body = JSON.parse(req.postData());
      puts.features.push(body);
      backend.simulation = !!body.simulation;
    }
    await route.fulfill({ status: 200, contentType: 'application/json',
      body: JSON.stringify({ ok: true, data: { simulation: backend.simulation }, error: null }) });
  });
  await page.goto('/system');
  await waitForPage(page, 'System');
  assert.ok(!(await navNames(page)).includes('Simulation'), 'off by default keeps the entry hidden');
  assert.equal(await page.locator('#feature-simulation').isChecked(), false);
  assert.equal(await page.locator('#save-features').isDisabled(), true);
  pass('features off: toggle unchecked, save disabled, no Simulation entry');

  await flip(page.locator('#feature-simulation'));
  assert.equal(await page.locator('#save-features').isDisabled(), false);
  pass('features: save enables when dirty');

  await page.locator('#save-features').click();
  await page.waitForFunction(() => navItems().some(([n]) => n === 'Simulation'), null, { timeout: 8000 });
  /* The panel saves every feature it shows, so HTTPS rides along unchanged. */
  assert.deepEqual(puts.features, [{ simulation: true, https: false }]);
  pass('features on: PUT sent, Simulation entry appears without a reload');

  await openPage(page, 'Simulation');
  await waitForPage(page, 'Simulation');
  pass('Simulation page reachable while the feature is on');

  await page.goto('/simulation');
  await waitForPage(page, 'Simulation');
  assert.equal(new URL(page.url()).pathname, '/simulation');
  pass('direct /simulation route works while the feature is on');

  await page.goto('/system');
  await waitForPage(page, 'System');
  assert.equal(await page.locator('#feature-simulation').isChecked(), true);
  await flip(page.locator('#feature-simulation'));
  await page.locator('#save-features').click();
  await page.waitForFunction(() => !navItems().some(([n]) => n === 'Simulation'), null, { timeout: 8000 });
  assert.deepEqual(puts.features[1], { simulation: false, https: false });
  pass('features off again: Simulation entry disappears without a reload');

  // ---- Device hardware / audio capability card ---------------------------
  const device = {
    name: 'Kitchen LibreEcho', hostname: 'libreecho-dev',
    model: 'Amazon Echo (2nd generation)', serial: 'DEV-MOCK-4C454348',
    os_version: 'LibreEcho OS 0.13.7', kernel: '6.1.178+',
    hardware_revision: 'MediaTek MT8163', backend: 'mock',
    audio: {
      capture: { rate_hz: 16000, raw_channels: 9, microphones: 7, transport_channels: 2,
        format: 'pcm_s24_3le', valid_bits: 16,
        beamforming: '12 fixed superdirective beams on mics 0, 1, 3 and 4 with SNR-based beam selection',
        high_pass_hz: 80, digital_gain: '4.0x',
        response: 'flat within 0.5 dB, 200 Hz to 7 kHz',
        noise_floor_dbfs: -65.3, thd_n_percent_max: 0.2, clipping_from_input_amplitude: 16000 },
      output: { rate_hz: 48000, channels: 2, format: 'pcm_s16_le',
        mixer_volume_range: '0-175, unity at 127',
        buses: ['media', 'system', 'announcement', 'alarm'] },
      streaming: { decoders: [], available: ['sendspin', 'bluetooth-a2dp'],
        note: 'no compressed-audio decoder on this image' }
    }
  };
  let deviceBody = device;
  await page.route('**/api/v1/device', r => r.fulfill({ status: 200, contentType: 'application/json',
    body: JSON.stringify({ ok: true, data: deviceBody, error: null }) }));

  await page.goto('/device');
  await waitForPage(page, 'Device');
  const hw = page.locator('.hardware-card');
  await hw.waitFor({ timeout: 5000 });
  const hwText = await hw.innerText();
  for (const expected of ['MediaTek MT8163', '6.1.178+', 'DEV-MOCK-4C454348', 'Amazon Echo (2nd generation)',
                          '16 kHz', '9 raw channels', '7 microphones', '2 transport',
                          'pcm_s24_3le', '16 valid bits', '80 Hz', '4.0x', '-65.3 dBFS', 'up to 0.2 %',
                          '48 kHz', 'pcm_s16_le', '0-175, unity at 127', 'media, system, announcement, alarm',
                          'Sendspin, Bluetooth A2DP', 'None on this image']) {
    assert.ok(hwText.includes(expected), `hardware card is missing ${JSON.stringify(expected)}`);
  }
  assert.match(hwText, /no compressed-audio decoder, so the device cannot play a stream URL by itself/);
  assert.match(hwText, /already decoded, over Sendspin and Bluetooth A2DP/);
  assert.doesNotMatch(hwText, /undefined|\[object/);
  pass('device: hardware and audio capability card renders every reported field');

  // an older daemon with no audio object at all, and a partial one
  deviceBody = { name: 'Kitchen LibreEcho', hostname: 'libreecho-dev', model: 'Amazon Echo (2nd generation)',
    serial: 'DEV-MOCK', os_version: 'LibreEcho OS', kernel: '6.1.178+', hardware_revision: 'MediaTek MT8163', backend: 'mock' };
  await page.goto('/device');
  await waitForPage(page, 'Device');
  assert.match(await page.locator('.hardware-card').innerText(), /does not report audio capability/);
  assert.doesNotMatch(await page.locator('.hardware-card').innerText(), /undefined/);
  pass('device: no audio object degrades to a plain explanation');

  deviceBody = { name: 'x', hostname: 'y', model: 'Amazon Echo (2nd generation)', serial: 'S', os_version: 'o',
    kernel: '6.1.178+', hardware_revision: 'MediaTek MT8163', backend: 'mock',
    audio: { output: { rate_hz: 48000, buses: ['media'] } } };
  await page.goto('/device');
  await waitForPage(page, 'Device');
  const partial = await page.locator('.hardware-card').innerText();
  assert.match(partial, /48 kHz/);
  assert.doesNotMatch(partial, /Capture/);
  assert.doesNotMatch(partial, /undefined|NaN/);
  pass('device: a partial audio object renders only the fields that are present');
  await page.unroute('**/api/v1/device');

  // ---- Removed assistant panels ------------------------------------------
  /* The on-device assistant, its providers and the home location card are
     gone: the page must not render them, nor ask the daemon for them. */
  const assistantRequests = [];
  page.on('request', request => { if (/\/api\/v1\/(assistant|live)(\/|$|\?)/.test(request.url())) assistantRequests.push(request.url()); });
  await page.goto('/integrations');
  await waitForPage(page, 'Home Assistant');
  assert.equal(new URL(page.url()).pathname, '/home-assistant', 'the old Integrations address opens Home Assistant');
  await page.locator('.integration-grid').waitFor({ timeout: 5000 });
  for (const selector of ['.weather-provider', '.assistant-provider', '#assistant-auth-start',
    '#use-device-provider', '#use-live-provider', '#use-local-provider', '#wx-location'])
    assert.equal(await page.locator(selector).count(), 0, selector + ' is not rendered');
  const cards = await page.$$eval('.integration-grid > *', els => els.map(e => (e.querySelector('h3') || {}).textContent));
  assert.deepEqual(cards, INTEGRATION_CARDS, 'only the kept integrations render');
  assert.deepEqual(assistantRequests, [], 'the page never requests the removed assistant endpoints');
  pass('integrations: assistant, provider and home location panels are gone');

  await page.route('**/api/v1/light', route => route.fulfill({
    status: 200,
    contentType: 'application/json',
    body: JSON.stringify({ ok: true, data: {
      available: true, lux: 95, calibrated_lux: 95, visible: 93, infrared: 190,
      gain: 64, integration_us: 346368, auto_gain: false, powered: true,
      driver: 'tsl2540', bus: 'i2c 1-0039'
    }, error: null })
  }));
  await page.goto('/device');
  await waitForPage(page, 'Device');
  assert.equal(await page.locator('.light-panel').count(), 1, 'ambient light panel renders');
  assert.equal(await page.locator('.light-panel').evaluate(el => el.parentElement.classList.contains('settings-grid')), true, 'ambient light panel is a settings-grid item');
  assert.doesNotMatch(await page.locator('.light-panel').evaluate(el => el.parentElement.className), /button-row/);
  assert.match(await page.locator('.light-panel').innerText(), /i2c 1-0039/);
  pass('device: ambient light panel is outside the power-button row and reports its bus');
  await page.unroute('**/api/v1/light');

  const telemetryPage = await context.newPage();
  captureBrowserFailures(telemetryPage);
  const lightValues = [95, 20000];
  let lightStatusCalls = 0;
  await telemetryPage.route('**/api/v1/status', async route => {
    const response = await route.fetch();
    const body = await response.json();
    const call = lightStatusCalls++;
    body.data.light_lux = lightValues[Math.min(call, lightValues.length - 1)];
    if (call > 0) await new Promise(resolve => setTimeout(resolve, 5000));
    await route.fulfill({ response, body: JSON.stringify(body) });
  });
  await telemetryPage.goto('/');
  await waitForPage(telemetryPage, 'Overview');
  await telemetryPage.waitForFunction(() => document.querySelector('.status-panel')?.innerText.includes('20000 lux · Daylight'), null, { timeout: 8000 });
  assert.ok(lightStatusCalls >= 2, 'ambient light was fetched more than once');
  pass('overview: ambient-light metric refreshes with polled status telemetry');
  await telemetryPage.close();


  // ---- Simulation page: the response-time goal -----------------------------
  // Deliberately mixed: one run under the 1 s goal on stt+llm, the rest over,
  // so both markings are exercised and the median is not the same as the best.
  const simRuns = [
    { at: '2026-08-22T20:09:00.000Z', text: 'Alexa, what time is it?', wake: true, wake_latency_ms: 1200,
      max_utterance_ms: 6000, audio_ms: 5000, processing_ms: 2800, queue_to_transcript_ms: 8000,
      transcript_to_audio_ms: 1000, queue_to_first_audio_ms: 9000 },
    { at: '2026-08-22T20:08:00.000Z', text: 'Alexa, what is the weather?', wake: true, wake_latency_ms: 1240,
      max_utterance_ms: 6000, audio_ms: 5000, processing_ms: 3100, queue_to_transcript_ms: 8000,
      transcript_to_audio_ms: 1000, queue_to_first_audio_ms: 7000 },
    { at: '2026-08-22T20:07:00.000Z', text: 'Alexa, stop', wake: true, wake_latency_ms: 900,
      max_utterance_ms: 6000, audio_ms: 2000, processing_ms: 800, queue_to_transcript_ms: 2000,
      transcript_to_audio_ms: 1000, queue_to_first_audio_ms: 3000 }
  ];
  backend.simulation = true;
  await page.goto('/');
  await page.evaluate(h => localStorage.setItem('libreecho-simulation-history', JSON.stringify(h)), simRuns);
  await page.goto('/simulation');
  await waitForPage(page, 'Simulation');
  await page.waitForSelector('#sim-history table', { timeout: 8000 });

  const lastRun = await page.locator('.setting-panel', { has: page.getByRole('heading', { name: 'Last run' }) }).innerText();
  assert.match(lastRun, /Goal: under 1 s from the end of speech to the first audio out of the speaker/);
  assert.match(lastRun, /does not report end-of-speech to first audio, so it is not shown/);
  assert.match(lastRun, /stamped in whole seconds/);
  assert.match(lastRun, /upper bound/);
  assert.match(lastRun, /closest honest proxy/);
  pass('simulation: the goal is stated and the recorded value is labelled honestly');

  // stt+llm: 800 under goal (connected), 2800 and 3100 over (error-text)
  const sttCells = page.locator('.sim-table tbody tr td:nth-child(6)');
  assert.deepEqual(await sttCells.allInnerTexts(), ['2.80 s', '3.10 s', '800 ms']);
  assert.deepEqual(await sttCells.evaluateAll(els => els.map(e => e.className)),
    ['error-text', 'error-text', 'connected']);
  // request -> first audio: all three over the goal
  const firstAudioCells = page.locator('.sim-table tbody tr td:nth-child(7)');
  assert.deepEqual(await firstAudioCells.evaluateAll(els => els.map(e => e.className)),
    ['error-text', 'error-text', 'error-text']);
  assert.equal(await page.locator('.sim-table thead th').nth(6).innerText(), 'REQUEST → FIRST AUDIO');
  pass('simulation: both goal columns are marked with connected / error-text, no new colours');

  const summary = page.locator('.sim-summary');
  await summary.waitFor({ timeout: 5000 });
  const summaryText = await summary.innerText();
  // stt+llm: best 800 ms, median of [800, 2800, 3100] = 2800
  assert.match(summaryText, /STT \+ model\s+best 800 ms · median 2\.80 s over 3 runs/);
  // request -> first audio: best 3.00 s, median of [3000, 7000, 9000] = 7000
  assert.match(summaryText, /Request → first audio\s+best 3\.00 s · median 7\.00 s over 3 runs/);
  assert.equal(await summary.locator('span.connected').count(), 1, 'only the sub-second best is green');
  assert.match(await page.locator('#sim-history').innerText(), /largest cost today is speech-to-text plus the model/);
  pass('simulation: best and median summary over the stored runs, marked against the goal');

  await page.evaluate(() => localStorage.removeItem('libreecho-simulation-history'));
  if (failures.length) {
    console.error('browser failures:\n' + failures.join('\n'));
    process.exitCode = 1;
  } else {
    console.log(`\n${checks.length} checks passed, 0 console errors / page errors`);
  }
  await browser.close();
}

main().catch(e => { console.error(e); process.exit(1); });
