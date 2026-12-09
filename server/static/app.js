'use strict';

const $ = (id) => document.getElementById(id);

const LEVEL_TAG = {
  danger: '高度可疑',
  warn: '可疑',
  info: '提示',
  ok: '正常'
};
const LEVEL_RANK = { danger: 3, warn: 2, info: 1, ok: 0 };

const state = {
  report: null,
  running: false,
  stopping: false,
  autoTimer: null
};

// 当前视图。runCheck 需要它来判断"是否还在检查页里"。
let currentView = null;

function esc(value) {
  return String(value).replace(/[&<>"']/g, (c) => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
  }[c]));
}

function setStatus(text, kind) {
  const el = $('status');
  el.textContent = text;
  el.className = 'status' + (kind ? ' ' + kind : '');
}

/* ---------- 渲染 ---------- */

function renderFindings(findings) {
  const box = $('findings');
  const card = box.closest('.card');

  let worst = 'ok';
  for (const f of findings) {
    if ((LEVEL_RANK[f.level] ?? 0) > (LEVEL_RANK[worst] ?? 0)) {
      worst = f.level;
    }
  }
  card.dataset.level = worst;

  box.innerHTML = findings.map((f) => {
    const stoppable = f.pid && (f.level === 'danger' || f.level === 'warn');
    const action = f.action
      ? `<code class="finding-action">${esc(f.action)}</code>`
      : '';
    const button = stoppable
      ? `<button class="stop-btn ${esc(f.level)}" data-pid="${f.pid}">停止进程</button>`
      : '';
    const actions = (button || action)
      ? `<div class="finding-actions">${button}${action}</div>`
      : '';
    return `
      <div class="finding">
        <div class="finding-title">
          <span class="tag ${esc(f.level)}">${esc(LEVEL_TAG[f.level] || f.level)}</span>
          <span>${esc(f.title)}</span>
        </div>
        ${f.detail ? `<p class="finding-detail">${esc(f.detail)}</p>` : ''}
        ${actions}
      </div>`;
  }).join('');

  box.querySelectorAll('.stop-btn').forEach((btn) => {
    btn.addEventListener('click', () => onStop(btn));
  });
}

function renderBattery(b) {
  $('battery').innerHTML = `
    <dt>温度</dt><dd>${b.temperature.toFixed(1)} ℃</dd>
    <dt>状态</dt><dd>${esc(b.status || '未知')}</dd>
    <dt>电量</dt><dd>${b.capacity}%</dd>
    <dt>电流</dt><dd>${b.current} ${esc(b.unit)}</dd>`;
}

function renderCPU(c) {
  $('cpu').innerHTML = `
    <dt>总占用</dt><dd>${c.usedPercent.toFixed(1)}%</dd>
    <dt>占用核心</dt><dd>${c.usedCores.toFixed(2)} / ${c.totalCores.toFixed(0)}</dd>
    <dt>内核态</dt><dd>${c.kernelPercent.toFixed(0)}%</dd>`;
}

function renderSensors(sensors) {
  const box = $('sensors');
  if (!sensors || sensors.length === 0) {
    box.innerHTML = '<li><span>（读不到温度传感器）</span></li>';
    return;
  }
  box.innerHTML = sensors.map((s) => `
    <li>
      <span>${esc(s.type)}</span>
      <span>${s.temperature.toFixed(1)} ℃</span>
    </li>`).join('');
}

function renderTop(top) {
  const body = $('top');
  if (!top || top.length === 0) {
    body.innerHTML = '<tr><td colspan="4">没有采样到进程活动</td></tr>';
    return;
  }
  body.innerHTML = top.map((p) => {
    const hot = p.cpuPercent >= 80 ? ' class="hot"' : '';
    const name = p.ppid === 1 ? `${p.name}（PPid=1）` : p.name;
    return `
      <tr>
        <td>${p.pid}</td>
        <td class="num"${hot}>${p.cpuPercent.toFixed(1)}%</td>
        <td class="num">${p.kernelPercent}%</td>
        <td class="mono">${esc(name)}</td>
      </tr>`;
  }).join('');
}

function renderService(svc) {
  const el = $('service');
  if (!svc) {
    el.hidden = true;
    return;
  }
  el.hidden = false;
  el.className = 'service ' + (svc.root ? 'ok' : 'warn');
  el.textContent = svc.root
    ? `检查服务运行中（PID ${svc.pid}）· root 已就绪`
    : `检查服务运行中（PID ${svc.pid}）· 非 root，读不到其他进程，结果会漏`;
}

function render(report) {
  renderService(report.service);
  renderFindings(report.findings || []);
  renderBattery(report.battery);
  renderCPU(report.cpu);
  renderSensors(report.sensors);
  renderTop(report.top);
  $('log').textContent = report.log || '';
}

/* ---------- 检查 ---------- */

async function runCheck() {
  if (state.running) return;
  // 用户已经离开检查页时不要继续采样，否则首页/后台也会占用 CPU。
  if (currentView !== 'thermal') return;
  state.running = true;

  const windowSec = $('window').value;
  $('run').disabled = true;
  $('run').textContent = '采样中…';
  setStatus(`正在采样 ${windowSec} 秒，请稍候…`, 'busy');

  try {
    const res = await fetch(`/api/check?window=${encodeURIComponent(windowSec)}`, {
      cache: 'no-store'
    });
    if (!res.ok) {
      throw new Error(`HTTP ${res.status}`);
    }
    const report = await res.json();
    state.report = report;
    render(report);
    $('result').hidden = false;
    setStatus(`检查完成 · ${report.generatedAt}`);
  } catch (err) {
    setStatus(`检查失败：${err.message}。请确认后端服务正在运行。`, 'error');
  } finally {
    state.running = false;
    $('run').disabled = false;
    $('run').textContent = '开始检查';
  }
}

/* ---------- 停止异常进程 ---------- */

// 页面内确认框。WebView 默认没有实现 window.confirm，调用会静默返回
// false，导致按钮点了没反应，所以必须自己实现。
function askConfirm(title, message) {
  return new Promise((resolve) => {
    const modal = $('modal');
    $('modal-title').textContent = title;
    $('modal-text').textContent = message;
    modal.hidden = false;
    requestAnimationFrame(() => modal.classList.add('show'));

    const finish = (result) => {
      modal.classList.remove('show');
      modal.hidden = true;
      $('modal-ok').removeEventListener('click', onOk);
      $('modal-cancel').removeEventListener('click', onCancel);
      modal.removeEventListener('click', onBackdrop);
      resolve(result);
    };
    const onOk = () => finish(true);
    const onCancel = () => finish(false);
    const onBackdrop = (e) => { if (e.target === modal) finish(false); };

    $('modal-ok').addEventListener('click', onOk);
    $('modal-cancel').addEventListener('click', onCancel);
    modal.addEventListener('click', onBackdrop);
  });
}

async function onStop(btn) {
  if (state.stopping || !state.report) return;

  const pid = Number(btn.dataset.pid);
  const finding = (state.report.findings || []).find((f) => f.pid === pid);
  const title = finding ? finding.title : `PID ${pid}`;

  const confirmed = await askConfirm(
    '确认停止这个进程？',
    `${title}\n\n会先发送 SIGTERM，2 秒后仍在则发送 SIGKILL。\n关键系统进程会被服务端拒绝。`
  );
  if (!confirmed) return;

  state.stopping = true;
  btn.disabled = true;
  btn.textContent = '停止中…';
  await doStop(pid, false);
  state.stopping = false;
  btn.disabled = false;
  btn.textContent = '停止进程';
}

async function doStop(pid, force) {
  setStatus(`正在停止 PID ${pid}…`, 'busy');
  try {
    const res = await fetch('/api/stop', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        pid,
        mode: 'kill',
        token: state.report.stopToken,
        force: !!force
      })
    });
    const data = await res.json();

    if (data.ok) {
      setStatus(`PID ${pid}：${data.message}，正在重新检查…`);
      setTimeout(runCheck, 700);
      return;
    }

    // 被"系统进程"规则拦下时，给一次明确说明风险后的强制选择。
    if (!force && data.message.indexOf('系统进程') >= 0) {
      const forced = await askConfirm(
        '该进程被判定为系统进程',
        `${data.message}\n\n它可能是系统关键服务，也可能是你自己用 root 运行的程序。` +
        `\n确认无害后再强制停止；init、system_server 这类关键进程仍会被拒绝。`
      );
      if (forced) {
        await doStop(pid, true);
        return;
      }
    }

    setStatus(`PID ${pid} 停止失败：${data.message}`, 'error');
  } catch (err) {
    setStatus(`停止请求失败：${err.message}`, 'error');
  }
}

/* ---------- 复制日志 ---------- */

async function copyText(text) {
  // 127.0.0.1 / localhost 属于安全上下文，clipboard API 可用；
  // 通过局域网 IP 打开时不是安全上下文，必须退回 execCommand。
  if (navigator.clipboard && window.isSecureContext) {
    try {
      await navigator.clipboard.writeText(text);
      return true;
    } catch (err) {
      // 继续尝试降级方案
    }
  }
  const ta = document.createElement('textarea');
  ta.value = text;
  ta.setAttribute('readonly', '');
  ta.style.position = 'fixed';
  ta.style.top = '-1000px';
  ta.style.opacity = '0';
  document.body.appendChild(ta);
  ta.select();
  ta.setSelectionRange(0, ta.value.length);
  let ok = false;
  try {
    ok = document.execCommand('copy');
  } catch (err) {
    ok = false;
  }
  document.body.removeChild(ta);
  return ok;
}

async function onCopy() {
  if (!state.report || !state.report.log) {
    setStatus('还没有检查结果，先点「开始检查」。', 'error');
    return;
  }
  const btn = $('copy');
  const ok = await copyText(state.report.log);
  btn.textContent = ok ? '已复制' : '复制失败';
  if (!ok) {
    setStatus('浏览器拒绝了剪贴板访问，请手动选中下方日志复制。', 'error');
  }
  setTimeout(() => { btn.textContent = '复制日志'; }, 1600);
}

/* ---------- 自动刷新 ---------- */

function toggleAuto(enabled) {
  if (state.autoTimer) {
    clearInterval(state.autoTimer);
    state.autoTimer = null;
  }
  if (enabled) {
    state.autoTimer = setInterval(() => {
      if (!state.running) runCheck();
    }, 30000);
  }
}


/* ---------- 系统状态页 ---------- */

const statusPage = { timer: null, busy: false };

const BATTERY_STATUS_TEXT = {
  Charging: '充电中',
  Full: '已充满',
  Discharging: '放电中',
  'Not charging': '未充电'
};

/* 每核卡片：最近 5 秒占用柱 + 同簇共用的当前上限 / 硬件上限。 */

const CORE_BARS = 5;            // 与后端 kCoreHistorySeconds 对应
const coreTiles = new Map();    // core id -> 已缓存的 DOM 节点，原地更新才能让柱子平滑变化
let coreSignature = '';         // 核列表变化时才重建 DOM

function coreTileTemplate(id) {
  return `<div class="core-tile" data-core="${id}">
    <div class="core-top">
      <span class="core-name">cpu${id}</span>
      <span class="core-value">—</span>
    </div>
    <div class="core-bars">${'<i></i>'.repeat(CORE_BARS)}</div>
    <div class="core-freq"><b>—</b><span></span></div>
    <div class="core-range"></div>
  </div>`;
}

function buildCoreTiles(cores) {
  const grid = $('status-cores');
  grid.innerHTML = cores.map((core) => coreTileTemplate(Number(core.id))).join('');
  coreTiles.clear();
  for (const tile of grid.children) {
    coreTiles.set(Number(tile.dataset.core), {
      value: tile.querySelector('.core-value'),
      bars: Array.from(tile.querySelectorAll('.core-bars i')),
      freq: tile.querySelector('.core-freq b'),
      unit: tile.querySelector('.core-freq span'),
      range: tile.querySelector('.core-range')
    });
  }
}

// core → 调频组，用来取同簇共用的当前上限与硬件上限。
function clusterIndex(cpu) {
  const index = new Map();
  for (const cluster of cpu.clusters || []) {
    for (const id of cluster.cpus || []) index.set(Number(id), cluster);
  }
  return index;
}

function ghz(khz) {
  return Math.round((Number(khz) || 0) / 10000) / 100;
}

function hwLimitText(cluster) {
  if (!cluster) return '';
  const hwMax = ghz(cluster.hwMaxFreqKHz);
  return hwMax > 0 ? `硬件上限 ${hwMax.toFixed(2)}` : '';
}

function renderCoreTiles(cpu) {
  const cores = cpu.cores || [];
  const signature = cores.map((core) => Number(core.id)).join(',');
  if (signature !== coreSignature) {
    coreSignature = signature;
    buildCoreTiles(cores);
  }

  const clusters = clusterIndex(cpu);
  for (const core of cores) {
    const nodes = coreTiles.get(Number(core.id));
    if (!nodes) continue;

    // 不足 5 秒（服务刚启动）时左边补 0；最多只画 5 根。
    const history = Array.isArray(core.usedHistory) ? core.usedHistory.slice(-CORE_BARS) : [];
    const samples = new Array(CORE_BARS - history.length).fill(0).concat(
      history.map((value) => Math.min(100, Math.max(0, Number(value) || 0))));

    // 最高的一根标黄；并列时取最新的，全 0 不标。
    let hot = -1;
    for (let i = 0; i < samples.length; ++i) {
      if (samples[i] > 0 && (hot < 0 || samples[i] >= samples[hot])) hot = i;
    }
    nodes.bars.forEach((bar, i) => {
      bar.style.height = samples[i] + '%';
      bar.classList.toggle('hot', i === hot);
    });

    const percent = Math.min(100, Math.max(0, Number(core.usedPercent) || 0));
    nodes.value.textContent = Math.round(percent) + '%';

    // 大数字显示这一调频组当前生效的频率上限（scaling_max_freq），不是瞬时主频。
    const cluster = clusters.get(Number(core.id));
    const capKHz = cluster ? Number(cluster.maxFreqKHz) || 0 : 0;
    nodes.freq.textContent = capKHz > 0 ? ghz(capKHz).toFixed(2) : '—';
    nodes.unit.textContent = capKHz > 0 ? 'GHz' : '';
    nodes.range.textContent = hwLimitText(cluster);
  }
}

function renderStatusCpu(cpu) {
  if (!cpu || !cpu.available) {
    $('status-cpu-value').textContent = '—';
    $('status-cpu-summary').textContent = '采样中…';
    $('status-core-count').textContent = '';
    coreSignature = '';
    coreTiles.clear();
    $('status-cores').innerHTML = '';
    return;
  }

  const percent = Math.min(100, Math.max(0, Number(cpu.usedPercent) || 0));
  $('status-cpu-value').textContent = percent.toFixed(1) + '%';
  $('status-core-count').textContent = `（${(cpu.cores || []).length} 核）`;
  $('status-cpu-summary').textContent =
    `已用核心 ${(Number(cpu.usedCores) || 0).toFixed(2)} / ${Math.round(Number(cpu.totalCores) || 0)}`
    + ` · 内核态 ${Math.round(Number(cpu.kernelPercent) || 0)}%`;

  renderCoreTiles(cpu);
}

function renderStatusBattery(battery) {
  const fill = $('status-battery-fill');
  const shell = $('status-battery-shell');

  if (!battery || !battery.status) {
    $('status-battery-value').textContent = '—';
    fill.style.width = '0%';
    fill.className = 'battery-fill';
    shell.classList.remove('charging');
    $('status-battery-detail').innerHTML = '<dt>状态</dt><dd>读不到电池节点</dd>';
    return;
  }

  const percent = Math.min(100, Math.max(0, Number(battery.capacity) || 0));
  const charging = Boolean(battery.charging);

  $('status-battery-value').textContent = percent + '%';
  fill.style.width = percent + '%';
  fill.className = 'battery-fill' + (
    charging ? ' charging' : percent <= 20 ? ' low' : percent <= 40 ? ' warn' : '');
  shell.classList.toggle('charging', charging);

  const current = Number(battery.current) || 0;
  const design = Number(battery.designCapacityMah) || 0;
  const full = Number(battery.fullCapacityMah) || 0;
  const remaining = Number(battery.currentCapacityMah) || 0;
  const healthPercent = Number(battery.healthPercent) || 0;
  const capacityRatio = design > 0 && full > 0 ? (full / design) * 100 : 0;

  const powerName = charging ? '充电功率'
    : battery.status === 'Discharging' ? '放电功率' : '功率';

  const rows = [
    ['状态', BATTERY_STATUS_TEXT[battery.status] || battery.status],
    ['温度', (Number(battery.temperature) || 0).toFixed(1) + ' ℃'],
    ['电流', current + ' ' + (battery.unit || 'mA')],
    ['电压', (Number(battery.voltage) || 0).toFixed(2) + ' V'],
    [powerName, (Number(battery.power) || 0).toFixed(2) + ' W'],
    ['设计容量', design ? design + ' mAh' : '—'],
    ['满充容量', full ? full + ' mAh' : '—'],
    ['剩余容量', remaining ? '≈ ' + remaining + ' mAh' : '—'],
    ['电池健康', healthPercent ? healthPercent + '%（系统）'
      : (capacityRatio ? capacityRatio.toFixed(1) + '%' : '—')],
    ['容量比', capacityRatio ? capacityRatio.toFixed(1) + '%' : '—'],
    ['循环次数', battery.cycleCount ? battery.cycleCount + ' 次' : '—'],
    ['技术', battery.technology || '—']
  ];
  $('status-battery-detail').innerHTML =
    rows.map(([name, value]) => `<dt>${name}</dt><dd>${esc(value)}</dd>`).join('');
}

function renderStatusSensors(sensors) {
  if (!sensors || sensors.length === 0) {
    $('status-sensors').innerHTML = '<li><span>（读不到温度传感器）</span></li>';
    return;
  }
  $('status-sensors').innerHTML = sensors.map((sensor) => `
    <li><span>${esc(sensor.type)}</span><span>${(Number(sensor.temperature) || 0).toFixed(1)} ℃</span></li>`).join('');
}

function renderStatusScreen(screen) {
  const data = screen || {};
  const brightness = Number(data.brightnessPercent);
  const hasPower = Boolean(data.hasPower);
  const watts = Number(data.watts) || 0;
  const windowMinutes = Number(data.windowMinutes) || 60;

  $('status-screen-value').textContent = hasPower ? watts.toFixed(2) + ' W' : '—';

  const rows = [['亮度', brightness >= 0 ? brightness + '%' : '—']];
  if (hasPower) {
    rows.push(['统计窗口', `近 ${windowMinutes} 分钟`]);
    rows.push(['来源', '系统管家能耗统计']);
  } else {
    rows.push(['屏幕功耗', '读不到系统能耗']);
  }
  $('status-screen-detail').innerHTML =
    rows.map(([name, value]) => `<dt>${name}</dt><dd>${esc(value)}</dd>`).join('');
}

function formatChargeTime(ms, withDate) {
  const date = new Date(ms);
  const pad = (value) => String(value).padStart(2, '0');
  const clock = `${pad(date.getHours())}:${pad(date.getMinutes())}`;
  return withDate ? `${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${clock}` : clock;
}

function buildBatteryCurveSvg(points) {
  const left = 30;
  const right = 308;
  const top = 8;
  const bottom = 96;
  const plotWidth = right - left;
  const plotHeight = bottom - top;
  const color = '#07c160';

  const ticks = [0, 25, 50, 75, 100].map((value) => {
    const y = bottom - (value / 100) * plotHeight;
    const label = value % 50 === 0
      ? `<text class="chart-tick" x="${left - 4}" y="${(y + 3.5).toFixed(1)}" text-anchor="end">${value}%</text>`
      : '';
    return `<line class="chart-grid" x1="${left}" y1="${y.toFixed(1)}" x2="${right}" y2="${y.toFixed(1)}"/>${label}`;
  }).join('');

  const first = points[0];
  const last = points[points.length - 1];
  const span = Math.max(1, last.t - first.t);
  const coords = points.map((point) => ({
    x: left + plotWidth * ((point.t - first.t) / span),
    y: bottom - (Math.min(100, Math.max(0, point.percent)) / 100) * plotHeight
  }));
  const line = coords
    .map((point, index) => `${index === 0 ? 'M' : 'L'}${point.x.toFixed(1)} ${point.y.toFixed(1)}`)
    .join(' ');
  const area = `${line} L${coords[coords.length - 1].x.toFixed(1)} ${bottom} L${coords[0].x.toFixed(1)} ${bottom} Z`;

  return `<svg viewBox="0 0 320 120" role="presentation">
    <defs>
      <linearGradient id="curveFill" x1="0" y1="0" x2="0" y2="1">
        <stop offset="0" stop-color="${color}" stop-opacity="0.28"/>
        <stop offset="1" stop-color="${color}" stop-opacity="0"/>
      </linearGradient>
    </defs>
    ${ticks}
    <path d="${area}" fill="url(#curveFill)"/>
    <path d="${line}" fill="none" stroke="${color}" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"/>
    <circle cx="${coords[coords.length - 1].x.toFixed(1)}" cy="${coords[coords.length - 1].y.toFixed(1)}" r="2.6" fill="${color}"/>
    <text class="chart-tick" x="${left}" y="112">${formatChargeTime(first.t, true)}</text>
    <text class="chart-tick" x="${right}" y="112" text-anchor="end">${formatChargeTime(last.t, span > 24 * 3600000)}</text>
  </svg>`;
}

function formatWatts(value) {
  const rounded = Math.round(value * 10) / 10;
  return (Number.isInteger(rounded) ? String(rounded) : rounded.toFixed(1)) + ' W';
}

// 充电功率图：Y 轴以本次会话峰值为顶，均分 4 档。
function buildPowerChartSvg(points) {
  const left = 44;
  const right = 308;
  const top = 8;
  const bottom = 96;
  const plotWidth = right - left;
  const plotHeight = bottom - top;
  const color = '#3b82f6';

  const values = points.map((point) => Math.max(0, Number(point.watts) || 0));
  const peak = Math.max(1, ...values);
  // 以本次充电的峰值为顶、均分 4 档。
  const topWatt = peak;

  const ticks = [0, 0.25, 0.5, 0.75, 1].map((fraction) => {
    const value = topWatt * fraction;
    const y = bottom - fraction * plotHeight;
    return `<line class="chart-grid" x1="${left}" y1="${y.toFixed(1)}" x2="${right}" y2="${y.toFixed(1)}"/>
      <text class="chart-tick" x="${left - 4}" y="${(y + 3.5).toFixed(1)}" text-anchor="end">${formatWatts(value)}</text>`;
  }).join('');

  const first = points[0];
  const last = points[points.length - 1];
  const span = Math.max(1, last.t - first.t);
  const coords = points.map((point) => ({
    x: left + plotWidth * ((point.t - first.t) / span),
    y: bottom - (Math.min(topWatt, Math.max(0, Number(point.watts) || 0)) / topWatt) * plotHeight
  }));
  const line = coords
    .map((point, index) => `${index === 0 ? 'M' : 'L'}${point.x.toFixed(1)} ${point.y.toFixed(1)}`)
    .join(' ');
  const area = `${line} L${coords[coords.length - 1].x.toFixed(1)} ${bottom} L${coords[0].x.toFixed(1)} ${bottom} Z`;

  return `<svg viewBox="0 0 320 120" role="presentation">
    <defs>
      <linearGradient id="powerFill" x1="0" y1="0" x2="0" y2="1">
        <stop offset="0" stop-color="${color}" stop-opacity="0.28"/>
        <stop offset="1" stop-color="${color}" stop-opacity="0"/>
      </linearGradient>
    </defs>
    ${ticks}
    <path d="${area}" fill="url(#powerFill)"/>
    <path d="${line}" fill="none" stroke="${color}" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"/>
    <circle cx="${coords[coords.length - 1].x.toFixed(1)}" cy="${coords[coords.length - 1].y.toFixed(1)}" r="2.6" fill="${color}"/>
    <text class="chart-tick" x="${left}" y="112">${formatChargeTime(first.t, true)}</text>
    <text class="chart-tick" x="${right}" y="112" text-anchor="end">${formatChargeTime(last.t, span > 24 * 3600000)}</text>
  </svg>`;
}

function renderCurveCard(data) {
  const charging = Boolean(data.battery && data.battery.charging);
  const title = $('status-curve-title');
  const badge = $('status-curve-badge');
  const chart = $('status-curve-chart');
  const meta = $('status-curve-meta');

  title.textContent = charging ? '充电功率' : '掉电曲线';
  badge.hidden = false;
  badge.dataset.mode = charging ? 'charging' : 'discharging';
  badge.textContent = charging ? '充电中' : '放电中';

  if (charging) {
    const points = (data.chargePower && data.chargePower.points) || [];
    if (!data.chargePower || !data.chargePower.available || points.length < 2) {
      chart.innerHTML = '';
      meta.textContent = '正在记录充电功率…（每 3 秒一个点）';
      return;
    }
    chart.innerHTML = buildPowerChartSvg(points);
    const values = points.map((point) => Math.max(0, Number(point.watts) || 0));
    const peak = Math.max(...values);
    const average = values.reduce((sum, value) => sum + value, 0) / values.length;
    const first = points[0];
    const last = points[points.length - 1];
    const span = last.t - first.t;
    meta.textContent = `${formatChargeTime(first.t, true)} – ${formatChargeTime(last.t, span > 24 * 3600000)} · 最高 ${peak.toFixed(1)} W · 平均 ${average.toFixed(1)} W`;
    return;
  }

  const points = (data.dischargeCurve && data.dischargeCurve.points) || [];
  if (!data.dischargeCurve || !data.dischargeCurve.available || points.length < 2) {
    chart.innerHTML = '';
    meta.textContent = '暂无电量记录：拔电后会自动开始记录';
    return;
  }
  chart.innerHTML = buildBatteryCurveSvg(points);
  const first = points[0];
  const last = points[points.length - 1];
  const minutes = Math.max(0, Math.round((last.t - first.t) / 60000));
  meta.textContent = `${formatChargeTime(first.t, true)} – ${formatChargeTime(last.t, (last.t - first.t) > 24 * 3600000)} · ${first.percent}% → ${last.percent}%（${minutes} 分钟）`;
}

function renderStatusPage(data) {
  renderStatusCpu(data.cpu);
  renderStatusBattery(data.battery);
  renderStatusSensors(data.sensors);
  renderStatusScreen(data.screen);
  renderCurveCard(data);
}

function setStatusMessage(text, kind) {
  const el = $('status-msg');
  el.textContent = text || '';
  el.className = 'status' + (kind ? ' ' + kind : '');
}

async function loadStatusPage() {
  if (statusPage.busy) return;
  statusPage.busy = true;
  setStatusMessage('正在读取…', 'busy');
  try {
    const res = await fetch('/api/status', { cache: 'no-store' });
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const data = await res.json();
    renderStatusPage(data);
    setStatusMessage(`更新于 ${data.ts || '—'}`);
  } catch (err) {
    setStatusMessage('读取失败：' + (err.message || err), 'error');
  } finally {
    statusPage.busy = false;
  }
}

function ensureStatusTimer() {
  if (!statusPage.timer) statusPage.timer = setInterval(loadStatusPage, 2000);
}

function stopStatusTimer() {
  if (statusPage.timer) {
    clearInterval(statusPage.timer);
    statusPage.timer = null;
  }
}

function enterStatusPage() {
  loadStatusPage();
  if ($('status-auto').checked) ensureStatusTimer();
}

function leaveStatusPage() {
  stopStatusTimer();
}

/* ---------- 运行中的应用 ---------- *//* ---------- 运行中的应用 ---------- */

const procState = { token: '', procs: [], timer: null, busy: false, stopping: false };

async function loadProcs() {
  if (procState.busy || procState.stopping) return;
  procState.busy = true;
  const status = $('procs-status');
  status.textContent = '正在读取进程列表…';
  status.className = 'status busy';
  $('procs-refresh').disabled = true;
  try {
    const res = await fetch('/api/procs', { cache: 'no-store' });
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const data = await res.json();
    procState.token = data.token;
    procState.procs = data.procs || [];
    renderProcs(procState.procs);
    status.textContent = `共 ${procState.procs.length} 个用户级进程 · ${data.ts}`;
    status.className = 'status';
  } catch (err) {
    status.textContent = '读取失败：' + (err.message || err);
    status.className = 'status error';
  } finally {
    procState.busy = false;
    $('procs-refresh').disabled = false;
  }
}

function renderProcs(procs) {
  const list = $('procs-list');
  if (!procs.length) {
    list.innerHTML = '<li class="proc-empty">没有正在运行的用户级进程。</li>';
    return;
  }
  list.innerHTML = procs.map((p) => {
    const tag = p.risk === 'high'
      ? '<span class="proc-tag high">高风险</span>'
      : (p.system ? '<span class="proc-tag system">系统</span>' : '');
    return `
    <li class="proc">
      <img class="proc-icon" alt="" data-pkg="${esc(p.name)}">
      <div class="proc-main">
        <span class="proc-name">${esc(p.name)}${tag}</span>
        <span class="proc-meta">PID ${p.pid} · uid ${p.uid} · ${p.threads} 线程 · ${p.rssMb.toFixed(0)} MB</span>
      </div>
      <div class="proc-side">
        <span class="proc-cpu">${p.cpu.toFixed(1)}%</span>
        <button class="stop-btn" data-pid="${p.pid}" data-name="${esc(p.name)}">停止</button>
      </div>
    </li>`;
  }).join('');

  list.querySelectorAll('.stop-btn').forEach((btn) => {
    btn.addEventListener('click', () => onProcStop(btn));
  });
  hydrateProcIcons(list);
}

// 图标要通过 WebView 的 MP 桥从 PackageManager 取（Go 服务拿不到）。
// 一次一个、每帧补一张，避免 100 个图标同步解码卡住页面。
function hydrateProcIcons(list) {
  if (!(window.MP && typeof window.MP.appIcon === 'function')) return;
  const imgs = Array.from(list.querySelectorAll('.proc-icon'));
  let i = 0;
  const step = () => {
    const img = imgs[i++];
    if (!img) return;
    try {
      const url = window.MP.appIcon(img.dataset.pkg);
      if (url) {
        img.src = url;
        img.classList.add('ready');
      }
    } catch (err) {
      // 取不到就保持占位块
    }
    setTimeout(step, 0);
  };
  step();
}

async function onProcStop(btn) {
  const pid = Number(btn.dataset.pid);
  const name = btn.dataset.name;
  const proc = procState.procs.find((p) => p.pid === pid);
  let risk = '';
  if (proc && proc.risk === 'high') {
    risk = '\n\n⚠ 该进程与系统界面、桌面或输入法直接相关。停止后系统可能立即重启它，期间可能出现黑屏、无法输入或界面闪退。';
  } else if (proc && proc.system) {
    risk = '\n\n这是预装系统应用，停止后可能被系统立即拉起，相关系统功能会短暂异常。';
  }
  const confirmed = await askConfirm(
    '确认停止这个进程？',
    `${name}（PID ${pid}）${risk}\n\n会先发送 SIGTERM，2 秒后仍在则发送 SIGKILL。`
  );
  if (!confirmed) return;

  procState.stopping = true;
  btn.disabled = true;
  btn.textContent = '停止中…';
  const status = $('procs-status');
  let ok = false;
  try {
    const res = await fetch('/api/procs/stop', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ pid, token: procState.token })
    });
    const data = await res.json();
    ok = !!data.ok;
    status.textContent = ok ? `${name}：${data.message}` : `停止失败：${data.message}`;
    status.className = 'status' + (ok ? '' : ' error');
  } catch (err) {
    status.textContent = '停止请求失败：' + (err.message || err);
    status.className = 'status error';
  } finally {
    procState.stopping = false;
    btn.disabled = false;
    btn.textContent = '停止';
  }
  if (ok) await loadProcs();
}

function toggleProcAuto(on) {
  if (procState.timer) {
    clearInterval(procState.timer);
    procState.timer = null;
  }
  if (on) procState.timer = setInterval(loadProcs, 5000);
}

/* ---------- 手机使用数据页 ---------- */

const usagePage = { busy: false };

function fmtUsageHours(ms) {
  return (Number(ms) / 3600000).toFixed(1);
}

function setUsageMessage(text, kind) {
  const el = $('usage-msg');
  el.textContent = text || '';
  el.className = 'status' + (kind ? ' ' + kind : '');
}

async function loadUsagePage(force) {
  if (usagePage.busy) return;
  usagePage.busy = true;
  $('usage-refresh').disabled = true;
  setUsageMessage('正在读取系统使用数据…', 'busy');
  try {
    const res = await fetch('/api/usage' + (force ? '?refresh=1' : ''), { cache: 'no-store' });
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const data = await res.json();
    renderUsagePage(data);
    setUsageMessage(`更新于 ${data.ts || '—'}`);
  } catch (err) {
    setUsageMessage('读取失败：' + (err.message || err), 'error');
  } finally {
    usagePage.busy = false;
    $('usage-refresh').disabled = false;
  }
}

function usageStat(label, value, unit, sub) {
  return `<div class="usage-stat">
    <span class="usage-stat-label">${label}</span>
    <span class="usage-stat-value">${value}${unit ? `<small>${unit}</small>` : ''}</span>
    <span class="usage-stat-sub">${sub}</span>
 </div>`;
}

function renderUsagePage(data) {
  const body = $('usage-body');
  if (!data || !data.available || !data.days || data.days.length === 0) {
    body.hidden = true;
    $('usage-range').textContent = '';
    setUsageMessage('读不到系统使用数据：需要 root，且系统管家要提供 smartpowerprovider 数据。', 'error');
    return;
  }
  body.hidden = false;
  $('usage-range').textContent =
    `${data.range.start} 至 ${data.range.end}`;

  renderUsageSummary(data);
  $('usage-slope-chart').innerHTML = buildUsageSlopeSvg(data);
  $('usage-slope-meta').textContent = usageSlopeMeta(data);
  $('usage-chart').innerHTML = buildUsageBarSvg(data.days, data.summary);
  $('usage-chart-meta').textContent = usageChartMeta(data);
  $('usage-level-chart').innerHTML = buildUsageLevelSvg(data);
  renderUsageLevelLegend(data);
  $('usage-level-meta').textContent = usageLevelMeta(data);
  renderUsageDays(data.days);
  renderUsageApps(data.apps);
}

function renderUsageSummary(data) {
  const summary = data.summary;
  const slope = data.slope || {};
  const avgScreen = summary.avgScreenMs / 3600000;
  const all = Number(slope.all) || 0;
  const on = Number(slope.screenOn) || 0;
  const off = Number(slope.screenOff) || 0;
  const fullHours = all > 0 ? 100 / all : 0;
  const onHours = on > 0 ? 100 / on : 0;
  const offHours = off > 0 ? 100 / off : 0;

  $('usage-stats').innerHTML = [
    usageStat('平均放电', all > 0 ? all.toFixed(1) : '—', all > 0 ? '%/h' : '',
      all > 0 ? `满电约 ${fullHours.toFixed(1)} 小时` : '没有放电区间'),
    usageStat('亮屏放电', on > 0 ? on.toFixed(1) : '—', on > 0 ? '%/h' : '',
      on > 0 ? `可亮屏 ${onHours.toFixed(1)} 小时` : '—'),
    usageStat('息屏放电', off > 0 ? off.toFixed(1) : '—', off > 0 ? '%/h' : '',
      off > 0 ? `纯待机约 ${offHours.toFixed(1)} 小时` : '—'),
    usageStat('日均亮屏', avgScreen.toFixed(1), '小时', `合计 ${(avgScreen * 7).toFixed(1)} 小时`)
  ].join('');

  const maxDay = data.days[slope.maxDrop];
  const minDay = data.days[slope.minDrop];
  const chargeHours = data.days.reduce((sum, day) => sum + day.chargeMs, 0) / 3600000;
  const dayName = (day) => `<span class="nowrap">${esc(day.label)} ${esc(day.weekday)}</span>`;
  const rateText = (value) => (Number(value) > 0 ? Number(value).toFixed(1) : '—');
  let note = '';
  if (maxDay && minDay) {
    note += `掉电最多的是 ${dayName(maxDay)}（${Math.round(maxDay.dropPercent)}%）：` +
      `亮屏 ${rateText(maxDay.screenOnRate)}、息屏 ${rateText(maxDay.screenOffRate)} %/h`;
    if (Number(maxDay.screenOffRate) > 0 && Number(maxDay.screenOffHours) >= 0.5) {
      note += `（其中 ${Number(maxDay.screenOffHours).toFixed(1)} 小时息屏掉了 ` +
        `${Math.round(Number(maxDay.screenOffRate) * Number(maxDay.screenOffHours))}%）`;
    }
    note += `；掉电最少的是 ${dayName(minDay)}（${Math.round(minDay.dropPercent)}%）：` +
      `亮屏 ${rateText(minDay.screenOnRate)}、息屏 ${rateText(minDay.screenOffRate)} %/h。`;
  }
  const steepest = slope.steepest;
  if (steepest && Number(steepest.startMs) > 0 && Number(steepest.rate) > 0) {
    const minutes = Math.max(1, Math.round((steepest.endMs - steepest.startMs) / 60000));
    note += `最陡的一段是 ${formatChargeTime(steepest.startMs, true)}–` +
      `${formatChargeTime(steepest.endMs, false)}（${minutes} 分钟掉 ${steepest.drop}%，` +
      `约 ${Number(steepest.rate).toFixed(1)} %/h，${steepest.screenOn ? '亮屏' : '息屏'}）。`;
  }
  if (chargeHours > 0.1) {
    note += `7 天累计充电 ${chargeHours.toFixed(1)} 小时（日均 ${(chargeHours / 7).toFixed(1)} 小时）。`;
  }
  $('usage-note').innerHTML = note;
}

function buildUsageBarSvg(days, summary) {
  const left = 34;
  const right = 310;
  const top = 16;
  const bottom = 104;
  const plotH = bottom - top;
  const hours = days.map((day) => Math.max(0, Number(day.screenMs) || 0) / 3600000);
  const peak = Math.max(1, ...hours);
  const topHour = Math.max(1, Math.ceil(peak / 4) * 4);
  const average = (Number(summary.avgScreenMs) || 0) / 3600000;

  const ticks = [0, .25, .5, .75, 1].map((fraction) => {
    const y = bottom - fraction * plotH;
    const value = topHour * fraction;
    const label = (Number.isInteger(value) ? value : value.toFixed(1)) + 'h';
    return `<line class="chart-grid" x1="${left}" y1="${y.toFixed(1)}" x2="${right}" y2="${y.toFixed(1)}"/>
      <text class="chart-tick" x="${left - 4}" y="${(y + 3.5).toFixed(1)}" text-anchor="end">${label}</text>`;
  }).join('');

  const slot = (right - left) / days.length;
  const barWidth = Math.min(22, slot * 0.5);
  const bars = days.map((day, index) => {
    const value = hours[index];
    const height = value / topHour * plotH;
    const center = left + slot * (index + 0.5);
    const y = bottom - height;
    const valueLabel = value > 0
      ? `<text class="chart-value" x="${center.toFixed(1)}" y="${(y - 4).toFixed(1)}" text-anchor="middle">${value.toFixed(1)}</text>`
      : '';
    return `<rect x="${(center - barWidth / 2).toFixed(1)}" y="${y.toFixed(1)}"
        width="${barWidth.toFixed(1)}" height="${Math.max(0, height).toFixed(1)}" rx="4"
        fill="#07c160" opacity=".9"/>${valueLabel}
      <text class="chart-tick" x="${center.toFixed(1)}" y="${bottom + 14}" text-anchor="middle">${esc(day.label)}</text>`;
  }).join('');

  const averageY = bottom - Math.min(topHour, average) / topHour * plotH;
  const averageLine = average > 0
    ? `<line x1="${left}" y1="${averageY.toFixed(1)}" x2="${right}" y2="${averageY.toFixed(1)}"
        stroke="#9aa3ad" stroke-width="1" stroke-dasharray="3 3"/>`
    : '';

  return `<svg viewBox="0 0 320 128" role="img" aria-label="近 7 天每日亮屏时长">
    ${ticks}${averageLine}${bars}
  </svg>`;
}

function usageChartMeta(data) {
  const days = data.days || [];
  let maxDay = null;
  for (const day of days) {
    if (!maxDay || day.screenMs > maxDay.screenMs) maxDay = day;
  }
  const average = data.summary.avgScreenMs / 3600000;
  const peak = maxDay ? fmtUsageHours(maxDay.screenMs) : '—';
  return `虚线为日均 ${average.toFixed(1)} 小时；最高 ${maxDay ? maxDay.label : '—'} ${peak} 小时。`;
}

const USAGE_LEVEL_COLORS = ['#07c160', '#3b82f6', '#f0a020', '#8b5cf6', '#ef4444', '#14b8a6', '#64748b'];
const USAGE_DAY_MS = 86400000;

// 把 7 天的电量点按天分开：每天的横轴都是 00:00–24:00。
function usageLevelSeries(data) {
  const days = data.days || [];
  const starts = days.map((day) => Number(day.startMs));
  const end = Number(data.range.endMs);
  const series = days.map(() => []);
  for (const point of data.levels || []) {
    const t = Number(point.t);
    let index = -1;
    for (let i = starts.length - 1; i >= 0; --i) {
      if (t >= starts[i]) {
        index = i;
        break;
      }
    }
    if (index < 0) continue;
    const dayEnd = index + 1 < starts.length ? starts[index + 1] : end;
    if (t >= dayEnd) continue;
    series[index].push(point);
  }
  return series;
}

function buildUsageSlopeSvg(data) {
  const left = 34;
  const right = 310;
  const top = 16;
  const bottom = 104;
  const plotH = bottom - top;
  const days = data.days || [];
  const onRates = days.map((day) => Math.max(0, Number(day.screenOnRate) || 0));
  const offRates = days.map((day) => Math.max(0, Number(day.screenOffRate) || 0));
  const peak = Math.max(1, ...onRates, ...offRates);
  const topRate = Math.max(2, Math.ceil(peak / 2) * 2);

  const ticks = [0, .25, .5, .75, 1].map((fraction) => {
    const y = bottom - fraction * plotH;
    const value = topRate * fraction;
    return `<line class="chart-grid" x1="${left}" y1="${y.toFixed(1)}" x2="${right}" y2="${y.toFixed(1)}"/>
      <text class="chart-tick" x="${left - 4}" y="${(y + 3.5).toFixed(1)}" text-anchor="end">${value.toFixed(0)}</text>`;
  }).join('');

  const slot = (right - left) / days.length;
  const barWidth = Math.min(9, slot * 0.3);
  const bars = days.map((day, index) => {
    const center = left + slot * (index + 0.5);
    const onX = center - barWidth - 1;
    const offX = center + 1;
    const onHeight = onRates[index] / topRate * plotH;
    const offHeight = offRates[index] / topRate * plotH;
    const onBar = onRates[index] > 0
      ? `<rect x="${onX.toFixed(1)}" y="${(bottom - onHeight).toFixed(1)}"
          width="${barWidth.toFixed(1)}" height="${Math.max(0, onHeight).toFixed(1)}" rx="2"
          fill="#f0a020" opacity=".9"/>`
      : '';
    const offBar = offRates[index] > 0
      ? `<rect x="${offX.toFixed(1)}" y="${(bottom - offHeight).toFixed(1)}"
          width="${barWidth.toFixed(1)}" height="${Math.max(0, offHeight).toFixed(1)}" rx="2"
          fill="#9aa3ad" opacity=".9"/>`
      : '';
    return onBar + offBar +
      `<text class="chart-tick" x="${center.toFixed(1)}" y="${bottom + 14}" text-anchor="middle">${esc(day.label)}</text>`;
  }).join('');

  return `<svg viewBox="0 0 320 128" role="img" aria-label="近 7 天每日亮屏/息屏放电斜率">
    ${ticks}${bars}
  </svg>`;
}

function usageSlopeMeta(data) {
  const slope = data.slope || {};
  const maxDay = data.days[slope.maxDrop];
  const minDay = data.days[slope.minDrop];
  let text = `亮屏平均 ${Number(slope.screenOn || 0).toFixed(1)}、` +
    `息屏平均 ${Number(slope.screenOff || 0).toFixed(1)} %/h`;
  if (maxDay) text += `；掉电最多 ${maxDay.label} ${Math.round(maxDay.dropPercent)}%`;
  if (minDay) text += `，最少 ${minDay.label} ${Math.round(minDay.dropPercent)}%`;
  return text + '。';
}

function buildUsageLevelSvg(data) {
  const left = 34;
  const right = 310;
  const top = 10;
  const bottom = 100;
  const plotW = right - left;
  const plotH = bottom - top;
  const days = data.days || [];
  const starts = days.map((day) => Number(day.startMs));
  const series = usageLevelSeries(data);

  const yTicks = [0, .25, .5, .75, 1].map((fraction) => {
    const y = bottom - fraction * plotH;
    return `<line class="chart-grid" x1="${left}" y1="${y.toFixed(1)}" x2="${right}" y2="${y.toFixed(1)}"/>
      <text class="chart-tick" x="${left - 4}" y="${(y + 3.5).toFixed(1)}" text-anchor="end">${Math.round(fraction * 100)}%</text>`;
  }).join('');

  const xTicks = [0, 6, 12, 18, 24].map((hour) => {
    const x = left + hour / 24 * plotW;
    return `<line class="chart-grid" x1="${x.toFixed(1)}" y1="${top}" x2="${x.toFixed(1)}" y2="${bottom}"/>
      <text class="chart-tick" x="${x.toFixed(1)}" y="${bottom + 14}" text-anchor="middle">${hour}</text>`;
  }).join('');

  const paths = series.map((points, index) => {
    if (points.length < 2) return '';
    const dayStart = starts[index];
    const path = points.map((point, i) => {
      const x = left + (Number(point.t) - dayStart) / USAGE_DAY_MS * plotW;
      const y = bottom - Math.min(100, Math.max(0, point.level)) / 100 * plotH;
      return `${i === 0 ? 'M' : 'L'}${x.toFixed(1)} ${y.toFixed(1)}`;
    }).join(' ');
    return `<path d="${path}" fill="none" stroke="${USAGE_LEVEL_COLORS[index % USAGE_LEVEL_COLORS.length]}"
      stroke-width="1.7" stroke-linejoin="round" stroke-linecap="round" opacity=".9"/>`;
  }).join('');

  return `<svg viewBox="0 0 320 122" role="img" aria-label="近 7 天电量曲线，横轴 0 到 24 时">
    ${yTicks}${xTicks}${paths}
  </svg>`;
}

function renderUsageLevelLegend(data) {
  $('usage-level-legend').innerHTML = (data.days || []).map((day, index) =>
    `<span class="usage-legend-item"><i style="background:${USAGE_LEVEL_COLORS[index % USAGE_LEVEL_COLORS.length]}"></i>${esc(day.label)} ${esc(day.weekday)}</span>`
  ).join('');
}

function usageLevelMeta(data) {
  let min = 100;
  let max = 0;
  let hasLevels = false;
  for (const day of data.days) {
    if (day.hasLevel) {
      min = Math.min(min, day.levelMin);
      max = Math.max(max, day.levelMax);
      hasLevels = true;
    }
  }
  const average = Number((data.slope || {}).all) || 0;
  let text = '横轴 0–24 时，每天一条曲线';
  if (hasLevels) text += `；电量 ${min}% – ${max}%`;
  if (average > 0) text += `，平均放电 ${average.toFixed(1)} %/h`;
  return text + '。';
}

function renderUsageDays(days) {
  $('usage-days').innerHTML = days.map((day) => `<tr>
    <td>${esc(day.label)} <span class="usage-weekday">${esc(day.weekday)}</span></td>
    <td class="num">${day.dropPercent > 0 ? Math.round(day.dropPercent) + '%' : '—'}</td>
    <td class="num">${Number(day.screenOnRate) > 0 ? Number(day.screenOnRate).toFixed(1) + ' %/h' : '—'}</td>
    <td class="num">${Number(day.screenOffRate) > 0 ? Number(day.screenOffRate).toFixed(1) + ' %/h' : '—'}</td>
  </tr>`).join('');
}

function renderUsageApps(apps) {
  const list = $('usage-apps');
  if (!apps || apps.length === 0) {
    list.innerHTML = '<li class="usage-app-empty">没有应用使用数据。</li>';
    return;
  }
  list.innerHTML = apps.map((app) => `<li class="usage-app">
    <img class="usage-app-icon" alt="" data-pkg="${esc(app.name)}">
    <div class="usage-app-main">
      <span class="usage-app-name">${esc(app.name)}</span>
      <span class="usage-app-meta">${fmtUsageHours(app.foregroundMs)} 小时 · ${Math.round(app.energyMah)} mAh</span>
    </div>
  </li>`).join('');
  hydrateUsageIcons();
}

function hydrateUsageIcons() {
  if (!(window.MP && typeof window.MP.appIcon === 'function')) return;
  const imgs = Array.from(document.querySelectorAll('#usage-apps .usage-app-icon'));
  let index = 0;
  const step = () => {
    const img = imgs[index++];
    if (!img) return;
    try {
      const url = window.MP.appIcon(img.dataset.pkg);
      if (url) {
        img.src = url;
        img.classList.add('ready');
      }
    } catch (err) {
      // 非应用包（如 display、system_idle）保持占位块
    }
    setTimeout(step, 0);
  };
  step();
}

function enterUsagePage() {
  loadUsagePage(false);
}

/* ---------- 初始化 ---------- */

$('run').addEventListener('click', runCheck);
$('copy').addEventListener('click', onCopy);
$('auto').addEventListener('change', (e) => toggleAuto(e.target.checked));
$('back').addEventListener('click', () => { location.hash = '#/'; });
$('procs-back').addEventListener('click', () => { location.hash = '#/'; });
$('procs-refresh').addEventListener('click', loadProcs);
$('procs-auto').addEventListener('change', (e) => toggleProcAuto(e.target.checked));
$('status-back').addEventListener('click', () => { location.hash = '#/'; });
$('usage-back').addEventListener('click', () => { location.hash = '#/'; });
$('usage-refresh').addEventListener('click', () => loadUsagePage(true));
$('status-refresh').addEventListener('click', loadStatusPage);
$('status-auto').addEventListener('change', (e) => {
  if (e.target.checked && currentView === 'status') ensureStatusTimer();
  else stopStatusTimer();
});

/* ---------- 路由 ----------
 * 用 hash 路由而不是一次性渲染，方便以后继续加功能页：
 * 新增功能 = 在 index.html 加一个 view + 这里加一条映射。
 */
const VIEWS = ['home', 'status', 'usage', 'thermal', 'procs'];

function route() {
  const hash = location.hash || '#/';
  let view = 'home';
  if (hash === '#/status') view = 'status';
  else if (hash === '#/usage') view = 'usage';
  else if (hash === '#/thermal') view = 'thermal';
  else if (hash === '#/procs') view = 'procs';

  if (view !== currentView) {
    currentView = view;
    for (const name of VIEWS) {
      const el = document.getElementById('view-' + name);
      if (el) el.hidden = (name !== view);
    }
    window.scrollTo(0, 0);
  }

  if (view !== 'procs') {
    // 离开列表页就停掉自动刷新，避免在后台一直读 /proc 耗电
    if ($('procs-auto').checked) {
      $('procs-auto').checked = false;
    }
    toggleProcAuto(false);
  }

  if (view !== 'thermal') {
    // 离开检查页就停掉自动刷新，避免在后台一直采样耗电
    if ($('auto').checked) {
      $('auto').checked = false;
    }
    toggleAuto(false);
  } else if (!state.report && !state.running) {
    // 只在真正进入检查页时才发起采样，首页不空转
    runCheck();
  }

  if (view === 'procs') loadProcs();

  // 状态页只在可见时轮询，离开立刻停掉，避免后台白耗电。
  if (view === 'status') enterStatusPage();
  else leaveStatusPage();

  if (view === 'usage') enterUsagePage();
}

// WebView 切到后台时停止轮询，回到前台且仍在状态页时恢复。
document.addEventListener('visibilitychange', () => {
  if (document.hidden) {
    stopStatusTimer();
  } else if (currentView === 'status') {
    enterStatusPage();
  }
});

window.addEventListener('hashchange', route);
route();
