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

function formatFrequency(khz) {
  const value = Number(khz) || 0;
  if (!value) return '—';
  return value >= 1000000
    ? (value / 1000000).toFixed(2) + ' GHz'
    : Math.round(value / 1000) + ' MHz';
}

function cpuLevel(percent) {
  return percent >= 80 ? 'danger' : percent >= 50 ? 'warn' : '';
}

const TIER_ORDER = { '超大核': 0, '大核': 1, '小核': 2 };

function tierRank(tier) {
  return Object.prototype.hasOwnProperty.call(TIER_ORDER, tier) ? TIER_ORDER[tier] : 3;
}

function tierBadge(tier) {
  if (!tier) return '';
  const kind = tier === '超大核' ? 'prime' : tier === '大核' ? 'big' : 'little';
  return `<span class="core-tier ${kind}">${esc(tier)}</span>`;
}

function sortClusters(clusters) {
  return (clusters || []).slice().sort((a, b) =>
    tierRank(a.tier) - tierRank(b.tier) ||
    (Number(b.hwMaxFreqKHz) || 0) - (Number(a.hwMaxFreqKHz) || 0));
}

function coreRowHtml(core) {
  const value = Math.min(100, Math.max(0, Number(core.usedPercent) || 0));
  const temperature = core.temperature === undefined || core.temperature === null
    ? '—'
    : Number(core.temperature).toFixed(1) + '℃';
  return `<div class="core">
    <span class="core-name">cpu${Number(core.id)}</span>
    <div class="core-meter" data-level="${cpuLevel(value)}"><i style="width:${value}%"></i></div>
    <span class="core-value">${value.toFixed(0)}%</span>
    <span class="core-freq">${formatFrequency(core.curFreqKHz)}</span>
    <span class="core-temp">${temperature}</span>
  </div>`;
}

// 每核按调频组归到「超大核 / 大核 / 小核」组里，而不是平铺 8 行。
function renderCoreGroups(cpu) {
  const clusters = sortClusters(cpu.clusters);
  const cores = cpu.cores || [];
  const byId = new Map(cores.map((core) => [Number(core.id), core]));
  const assigned = new Set();
  let html = '';

  for (const cluster of clusters) {
    const ids = (cluster.cpus || []).map(Number).filter((id) => byId.has(id));
    if (ids.length === 0) continue;
    ids.forEach((id) => assigned.add(id));
    html += `
      <div class="core-group">
        <div class="core-group-head">
          <span class="core-group-title">${tierBadge(cluster.tier)}${esc(cluster.name || 'CPU')}</span>
          <span class="core-group-meta">${ids.length} 核</span>
        </div>
        <div class="cores">${ids.map((id) => coreRowHtml(byId.get(id))).join('')}</div>
      </div>`;
  }

  const rest = cores.filter((core) => !assigned.has(Number(core.id)));
  if (rest.length > 0) {
    html += `
      <div class="core-group">
        <div class="core-group-head">
          <span class="core-group-title">${clusters.length ? '其他' : 'CPU'}</span>
          <span class="core-group-meta">${rest.length} 核</span>
        </div>
        <div class="cores">${rest.map(coreRowHtml).join('')}</div>
      </div>`;
  }
  $('status-cores').innerHTML = html;
}

function renderStatusCpu(cpu) {
  if (!cpu || !cpu.available) {
    $('status-cpu-value').textContent = '—';
    $('status-cpu-summary').innerHTML = '<dt>状态</dt><dd>采样中…</dd>';
    $('status-cores').innerHTML = '';
    return;
  }

  const percent = Math.min(100, Math.max(0, Number(cpu.usedPercent) || 0));
  $('status-cpu-value').textContent = percent.toFixed(1) + '%';
  $('status-cpu-summary').innerHTML = `
    <dt>已用核心</dt><dd>${(Number(cpu.usedCores) || 0).toFixed(2)} / ${Math.round(Number(cpu.totalCores) || 0)}</dd>
    <dt>内核态</dt><dd>${Math.round(Number(cpu.kernelPercent) || 0)}%</dd>`;

  renderCoreGroups(cpu);
}

function renderStatusClusters(clusters) {
  const sorted = sortClusters(clusters);
  if (sorted.length === 0) {
    $('status-clusters').innerHTML = '<li class="cluster-meta">（读不到调频节点）</li>';
    return;
  }
  $('status-clusters').innerHTML = sorted.map((cluster) => `
    <li>
      <div class="cluster-head">
        <span class="cluster-name">${tierBadge(cluster.tier)}${esc(cluster.name || 'CPU')}</span>
        <span class="cluster-freq">${formatFrequency(cluster.curFreqKHz)}</span>
      </div>
      <div class="cluster-meta">范围 ${formatFrequency(cluster.minFreqKHz)} – ${formatFrequency(cluster.maxFreqKHz)} · 硬件上限 ${formatFrequency(cluster.hwMaxFreqKHz)} · 调度 ${esc(cluster.governor || '—')}</div>
    </li>`).join('');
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
  return Math.round(value) + ' W';
}

// 充电功率图：Y 轴按本次会话峰值自动取整到 10W 档。
function buildPowerChartSvg(points) {
  const left = 34;
  const right = 308;
  const top = 8;
  const bottom = 96;
  const plotWidth = right - left;
  const plotHeight = bottom - top;
  const color = '#3b82f6';

  const values = points.map((point) => Math.max(0, Number(point.watts) || 0));
  const peak = Math.max(1, ...values);
  const topWatt = Math.max(10, Math.ceil(peak / 10) * 10);

  const ticks = [0, 0.5, 1].map((fraction) => {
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
  renderStatusClusters(data.cpu && data.cpu.clusters);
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

/* ---------- 初始化 ---------- */

$('run').addEventListener('click', runCheck);
$('copy').addEventListener('click', onCopy);
$('auto').addEventListener('change', (e) => toggleAuto(e.target.checked));
$('back').addEventListener('click', () => { location.hash = '#/'; });
$('procs-back').addEventListener('click', () => { location.hash = '#/'; });
$('procs-refresh').addEventListener('click', loadProcs);
$('procs-auto').addEventListener('change', (e) => toggleProcAuto(e.target.checked));
$('status-back').addEventListener('click', () => { location.hash = '#/'; });
$('status-refresh').addEventListener('click', loadStatusPage);
$('status-auto').addEventListener('change', (e) => {
  if (e.target.checked && currentView === 'status') ensureStatusTimer();
  else stopStatusTimer();
});

/* ---------- 路由 ----------
 * 用 hash 路由而不是一次性渲染，方便以后继续加功能页：
 * 新增功能 = 在 index.html 加一个 view + 这里加一条映射。
 */
const VIEWS = ['home', 'status', 'thermal', 'procs'];

function route() {
  const hash = location.hash || '#/';
  let view = 'home';
  if (hash === '#/status') view = 'status';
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
