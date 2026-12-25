// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

const { chromium } = require('playwright');
const fs = require('fs');
const path = require('path');

const BASE = process.env.FRAMEDAG_STUDIO_URL || 'http://127.0.0.1:5174';
const API = process.env.FRAMEDAG_API_URL || 'http://127.0.0.1:4000';
const OUT = process.env.FRAMEDAG_E2E_OUT || path.join(__dirname, '../../docs/e2e/training-gpu');
const IMG_DIR = process.env.FRAMEDAG_E2E_IMG_DIR || '/tmp/opencode/pw_e2e_images';
const PASSWORD = process.env.FRAMEDAG_E2E_PASSWORD || 'e2e-password-123';

const logLines = [];
function log(...args) {
  const line = `[${new Date().toISOString()}] ${args.map(String).join(' ')}`;
  console.log(line);
  logLines.push(line);
}

async function api(method, p, body, token) {
  const headers = { 'Content-Type': 'application/json' };
  if (token) headers.Authorization = `Bearer ${token}`;
  const res = await fetch(API + p, { method, headers, body: body ? JSON.stringify(body) : undefined });
  const text = await res.text();
  let json;
  try { json = JSON.parse(text); } catch { json = text; }
  return { status: res.status, body: json };
}

async function main() {
  fs.mkdirSync(OUT, { recursive: true });
  const login = await api('POST', '/v1/auth/login', { username: 'admin', password: PASSWORD });
  if (login.status !== 200 || !login.body.accessToken) throw new Error('API login failed: ' + JSON.stringify(login));
  const token = login.body.accessToken;
  log('API login ok');

  const browser = await chromium.launch({
    headless: true,
    executablePath: process.env.PLAYWRIGHT_CHROMIUM_PATH || undefined,
    args: ['--no-sandbox'],
  });
  const context = await browser.newContext({ viewport: { width: 1440, height: 1000 }, locale: 'zh-CN' });
  const page = await context.newPage();
  const consoleErrors = [];
  page.on('pageerror', (e) => consoleErrors.push('pageerror: ' + e.message));
  page.on('console', (msg) => { if (msg.type() === 'error') consoleErrors.push('console: ' + msg.text()); });

  const shot = async (name, fullPage = true) => {
    const file = path.join(OUT, name);
    await page.screenshot({ path: file, fullPage });
    log('screenshot', name);
  };
  const fieldInput = (label) =>
    page.locator(`label:text-is("${label}")`).locator('xpath=following-sibling::*[self::input or self::textarea]');
  const fieldSelect = (label) =>
    page.locator(`label:text-is("${label}")`).locator('xpath=following-sibling::select');

  try {
    // 1. Login
    await page.goto(BASE + '/', { waitUntil: 'domcontentloaded' });
    await page.waitForSelector('#password');
    await shot('01-login.png');
    await page.fill('#password', PASSWORD);
    await page.getByRole('button', { name: 'Sign in', exact: true }).click();
    await page.waitForSelector('aside', { timeout: 15000 });
    await page.waitForTimeout(500);
    log('UI login ok');

    // 2. Training workflow page
    await page.locator('aside button', { hasText: 'Training' }).click();
    await page.getByRole('heading', { name: /Training Workflows/ }).waitFor({ timeout: 10000 });
    await page.waitForTimeout(400);
    await shot('02-training-page.png');

    // 3. Create dataset via dialog
    await page.getByRole('button', { name: /New Dataset/ }).click();
    const dialog = page.getByRole('dialog');
    await dialog.waitFor();
    await dialog.locator('input').nth(0).fill('Playwright Colors');
    await dialog.locator('input').nth(1).fill('red,blue');
    await dialog.locator('input').nth(2).fill('Playwright E2E GPU training dataset');
    await page.waitForTimeout(200);
    const files = [
      ...Array.from({ length: 12 }, (_, i) => path.join(IMG_DIR, `red_${String(i).padStart(2, '0')}.bmp`)),
      ...Array.from({ length: 12 }, (_, i) => path.join(IMG_DIR, `blue_${String(i).padStart(2, '0')}.bmp`)),
    ];
    await dialog.locator('input[type=file]').setInputFiles(files);
    await page.waitForFunction(() => {
      const d = document.querySelector('[role="dialog"]');
      return d && d.querySelectorAll('select').length === 24;
    }, { timeout: 10000 });
    const selects = dialog.locator('select');
    for (let i = 0; i < 24; i++) {
      await selects.nth(i).selectOption(i < 12 ? 'red' : 'blue');
    }
    await page.waitForTimeout(300);
    await shot('03-dataset-dialog.png', false);
    await dialog.getByRole('button', { name: 'Create Dataset', exact: true }).click();
    await dialog.waitFor({ state: 'hidden', timeout: 15000 });
    await page.getByText('Playwright Colors').first().waitFor({ timeout: 10000 });
    await page.waitForTimeout(500);
    await shot('04-dataset-created.png');

    const datasets = await api('GET', '/v1/datasets', null, token);
    const ds = datasets.body.datasets.find((d) => d.name === 'Playwright Colors');
    if (!ds) throw new Error('created dataset not found via API');
    log('dataset created', ds.id, ds.sampleCount);

    // 4. Submit training job via UI (CUDA)
    await fieldSelect('Dataset').selectOption(ds.id);
    await fieldInput('Model Name').fill('pw-torch-cls');
    await fieldInput('Epochs').fill('8');
    await fieldInput('Batch Size').fill('8');
    await fieldInput('Input Size').fill('16');
    await fieldInput('Learning Rate').fill('0.005');
    await fieldInput('Validation Split').fill('0.25');
    await fieldSelect('Training Device').selectOption('cuda');
    await page.getByRole('button', { name: /Submit Training Job/ }).click();
    await page.waitForTimeout(120);
    await shot('05-training-submitted.png');
    await page.locator('tr', { hasText: 'pw-torch-cls training' }).getByText('succeeded', { exact: true }).waitFor({ timeout: 60000 });
    await page.waitForTimeout(500);
    await shot('06-training-succeeded.png');
    const jobs = await api('GET', '/v1/training-jobs', null, token);
    const job = jobs.body.jobs.find((j) => j.name.includes('pw-torch-cls'));
    if (!job) throw new Error('training job not found');
    if (job.status !== 'succeeded') throw new Error('job not succeeded: ' + JSON.stringify(job));
    if (!job.modelId) throw new Error('job has no modelId');
    if (job.metrics?.valAccuracy === undefined || job.metrics.valAccuracy < 0.8) throw new Error('bad metrics: ' + JSON.stringify(job.metrics));
    log('training succeeded', job.id, job.modelId, 'device=' + job.metrics?.device, 'valAcc=' + job.metrics?.valAccuracy);
    if (job.metrics?.device !== 'cuda') throw new Error('training did not use CUDA: ' + JSON.stringify(job.metrics));

    // Open job detail dialog
    await page.locator('tr', { hasText: 'pw-torch-cls training' }).click();
    const detail = page.getByRole('dialog');
    await detail.waitFor();
    await page.waitForTimeout(400);
    await shot('07-training-detail.png', false);
    await page.keyboard.press('Escape');
    await detail.waitFor({ state: 'hidden' }).catch(() => {});
    log('training detail screenshot ok');

    // 5. Models page
    await page.locator('aside button', { hasText: 'Models' }).click();
    await page.getByText('pw-torch-cls').first().waitFor({ timeout: 10000 });
    await page.waitForTimeout(500);
    await shot('08-models.png');
    const models = await api('GET', '/v1/models', null, token);
    const model = models.body.models.find((m) => m.id === job.modelId);
    if (!model) throw new Error('registered model not found');
    if (model.runtime !== 'libtorch' || model.device !== 'cuda') throw new Error('model metadata invalid: ' + JSON.stringify(model));
    log('model registered', model.id, model.runtime, model.device, JSON.stringify(model.labels));

    // 6. Create inference pipeline via API, then verify in Studio UI
    const pipelineId = 'pw-torch-infer';
    const dag = {
      id: pipelineId,
      name: 'PW Torch Infer',
      nodes: [
        { id: 'src', type: 'source.test_pattern', inputs: { width: 320, height: 240, target_fps: 5 } },
        { id: 'cls', type: 'torch.classifier', inputs: { model_id: model.id } },
        { id: 'out', type: 'sink.whip_preview' },
      ],
      edges: [
        { from: 'src:frame', to: 'cls:frame' },
        { from: 'cls:frame', to: 'out:frame' },
      ],
    };
    let pr = await api('POST', '/v1/pipelines', { id: pipelineId, name: 'PW Torch Infer', dag }, token);
    if (pr.status === 409) {
      pr = await api('PUT', `/v1/pipelines/${pipelineId}`, { name: 'PW Torch Infer', dag }, token);
    }
    if (pr.status !== 201 && pr.status !== 200) throw new Error('create pipeline failed ' + JSON.stringify(pr));
    log('pipeline created', pipelineId);

    await page.locator('aside button', { hasText: 'Pipeline Studio' }).click();
    await page.waitForTimeout(1200);
    if (!(await page.getByText('LibTorch Image Classification').count())) {
      const combo = page.getByRole('combobox').first();
      await combo.click();
      await page.getByRole('option', { name: /PW Torch Infer/ }).click();
      await page.waitForTimeout(800);
    }
    await page.getByText('LibTorch Image Classification').first().waitFor({ timeout: 10000 });
    await shot('09-pipeline-studio.png');

    // Debug single frame
    await page.getByRole('button', { name: /Step Debug Single Frame/ }).click();
    await page.getByText(/Single-Frame Step Debug Result/).waitFor({ timeout: 30000 });
    await page.waitForTimeout(700);
    const clsBtn = page.locator('button', { hasText: /^cls \(/ }).last();
    if (await clsBtn.count()) {
      await clsBtn.click();
      await page.waitForTimeout(400);
    }
    const preTexts = await page.locator('pre').allTextContents();
    if (!preTexts.some((t) => t.includes('classifications'))) {
      throw new Error('debug result missing classifications');
    }
    await shot('10-debug-classification.png');
    log('debug classification verified');

    // 7. Deploy via UI and check monitor
    await page.getByRole('button', { name: /Deploy and Run/ }).click();
    const deployDlg = page.getByRole('dialog');
    await deployDlg.waitFor();
    const combos = deployDlg.getByRole('combobox');
    await combos.nth(0).click();
    await page.getByRole('option', { name: /Use pipeline built-in source node/ }).click();
    await combos.nth(1).click();
    await page.getByRole('option', { name: /No policy \(always on\)/ }).click();
    await page.waitForTimeout(300);
    await shot('11-deploy-dialog.png', false);
    await deployDlg.getByRole('button', { name: /Confirm Deploy and Run/ }).click();
    await page.waitForTimeout(2500);
    await shot('12-live-monitor.png');

    // Wait for inference.classification event through API then show events page
    let classificationEvent = null;
    const deps = await api('GET', '/v1/deployments', null, token);
    const dep = deps.body.deployments.find((d) => d.pipelineId === pipelineId);
    if (!dep) throw new Error('deployment not found');
    for (let i = 0; i < 80; i++) {
      const ev = await api('GET', `/v1/events?eventType=inference.classification&deploymentId=${dep.id}&limit=5`, null, token);
      if (ev.status === 200 && ev.body.events && ev.body.events.length) {
        classificationEvent = ev.body.events[0];
        break;
      }
      await page.waitForTimeout(250);
    }
    if (!classificationEvent) throw new Error('classification event not found for deployment');
    if (classificationEvent.source?.runtime !== 'libtorch' || classificationEvent.source?.backend !== 'libtorch_cuda') {
      throw new Error('unexpected event source: ' + JSON.stringify(classificationEvent.source));
    }
    log('deployment classification event ok', dep.id, JSON.stringify(classificationEvent.source));

    await page.locator('aside button', { hasText: 'Events & Hard Examples' }).click();
    await page.waitForTimeout(1000);
    await shot('13-events.png');
    log('events page screenshot ok');

    // 8. i18n: default English, switch to Chinese and back, persisted locale
    const htmlLang = await page.evaluate(() => document.documentElement.lang);
    if (htmlLang !== 'en') throw new Error('default locale is not English: ' + htmlLang);
    await page.getByRole('button', { name: '简体中文' }).click();
    await page.waitForTimeout(300);
    if (!(await page.locator('aside').innerText()).includes('训练工作流')) {
      throw new Error('Chinese locale did not apply to sidebar');
    }
    if (!(await page.locator('main').innerText()).includes('事件中心与难例闭环')) {
      throw new Error('Chinese locale did not apply to page content');
    }
    await page.reload({ waitUntil: 'domcontentloaded' });
    await page.waitForSelector('aside', { timeout: 15000 });
    if ((await page.evaluate(() => localStorage.getItem('framedag_locale'))) !== 'zh') {
      throw new Error('locale preference was not persisted');
    }
    await page.getByRole('button', { name: 'English' }).click();
    await page.waitForTimeout(300);
    if (!(await page.locator('aside').innerText()).includes('Training')) {
      throw new Error('English locale did not restore');
    }
    log('i18n default=en, zh switch and persistence verified');

    fs.writeFileSync(path.join(OUT, 'run-log.txt'), logLines.join('\n') + '\n');
    fs.writeFileSync(path.join(OUT, 'result.json'), JSON.stringify({
      timestamp: new Date().toISOString(),
      dataset: { id: ds.id, sampleCount: ds.sampleCount, labels: ds.labels },
      trainingJob: { id: job.id, status: job.status, metrics: job.metrics, modelId: job.modelId },
      model: { id: model.id, runtime: model.runtime, device: model.device, labels: model.labels },
      pipelineId,
      deploymentId: dep.id,
      event: { eventType: classificationEvent.eventType, source: classificationEvent.source, payload: classificationEvent.payload },
      i18n: { defaultLocale: 'en', verifiedLocales: ['en', 'zh'], persistedKey: 'framedag_locale' },
      consoleErrors,
      screenshots: fs.readdirSync(OUT).filter((f) => f.endsWith('.png')).sort(),
    }, null, 2));
    await browser.close();
    console.log('PW_E2E_OK');
  } catch (e) {
    try { await shot('99-failure.png'); } catch {}
    log('FAILED:', e.stack || e.message);
    fs.writeFileSync(path.join(OUT, 'run-log.txt'), logLines.join('\n') + '\n');
    log('consoleErrors:', JSON.stringify(consoleErrors));
    try { await browser.close(); } catch {}
    console.error(e);
    process.exit(1);
  }
}

main().catch((e) => { console.error(e); process.exit(1); });
