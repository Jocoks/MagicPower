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


/* ---------- 运行中的应用 ---------- */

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

/* ---------- 路由 ----------
 * 用 hash 路由而不是一次性渲染，方便以后继续加功能页：
 * 新增功能 = 在 index.html 加一个 view + 这里加一条映射。
 */
const VIEWS = ['home', 'thermal', 'procs'];

function route() {
  const hash = location.hash || '#/';
  let view = 'home';
  if (hash === '#/thermal') view = 'thermal';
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
}

window.addEventListener('hashchange', route);
route();
