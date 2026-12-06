(() => {
  'use strict';

  const TOKEN = document.querySelector('meta[name="molt-token"]')?.getAttribute('content')
    || document.querySelector('meta[name="mole-token"]')?.getAttribute('content') || '';

  const VIEW_META = {
    clean: { title: 'System Clean', subtitle: 'Reclaim disk space safely across caches, logs, and temporary files' },
    ai: { title: 'AI Tool Care', subtitle: 'Separate safe-to-clean caches from preserved models, sessions, and tools' },
    analyze: { title: 'Disk Analyze', subtitle: 'Interactive squarified treemap and directory usage explorer' },
    purge: { title: 'Artifact Purge', subtitle: 'Clean stale project build directories like node_modules, target, and .venv' },
    installers: { title: 'Installers', subtitle: 'Find and remove old .deb, .AppImage, .iso, and archive installers' },
    optimize: { title: 'System Optimize', subtitle: 'Refresh system caches, vacuum SQLite databases, and verify health' },
    status: { title: 'Live System Status', subtitle: 'Real-time CPU, memory, disk I/O, network, thermals, and processes' },
    history: { title: 'History & Schedule', subtitle: 'Weekly automated cleanup schedule, system doctor, and audit log' },
  };

  const TREEMAP_COLORS = [
    '#059669', '#0284c7', '#4f46e5', '#7c3aed', '#0d9488',
    '#2563eb', '#0891b2', '#9333ea', '#16a34a', '#d97706',
    '#e11d48', '#475569',
  ];

  const state = {
    activeView: 'clean',
    loadedViews: new Set(),
    clean: { profile: 'safe', data: null, selected: new Set(), expanded: new Set(), busy: false },
    ai: { data: null, toolFilter: 'all', selectedTools: new Set(), busy: false },
    analyze: { rootPath: '', depth: 2, diff: false, data: null, currentNode: null, trail: [], busy: false },
    purge: { data: null, selected: new Set(), busy: false },
    installers: { data: null, selected: new Set(), busy: false },
    optimize: { data: null, busy: false },
    status: { data: null, timer: null, busy: false, cpuHist: [], memHist: [], ioHist: [] },
    history: { entries: null, schedule: null, doctor: null },
  };

  /* ---------- Utilities ---------- */

  const $ = (id) => document.getElementById(id);

  function esc(str) {
    return String(str ?? '')
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;')
      .replace(/'/g, '&#39;');
  }

  function formatBytes(bytes) {
    const n = Number(bytes) || 0;
    const neg = n < 0;
    const abs = Math.abs(n);
    if (abs < 1024) return `${neg ? '-' : ''}${Math.round(abs)} B`;
    const units = ['KiB', 'MiB', 'GiB', 'TiB', 'PiB'];
    let v = abs / 1024;
    let i = 0;
    while (v >= 1024 && i < units.length - 1) {
      v /= 1024;
      i++;
    }
    const decimals = v >= 100 ? 0 : v >= 10 ? 1 : 2;
    return `${neg ? '-' : ''}${v.toFixed(decimals)} ${units[i]}`;
  }

  function formatNum(n) {
    return (Number(n) || 0).toLocaleString();
  }

  function formatDuration(ms) {
    const v = Number(ms) || 0;
    if (v < 1000) return `${Math.round(v)} ms`;
    return `${(v / 1000).toFixed(2)} s`;
  }

  function formatUptime(sec) {
    const s = Math.max(0, Math.floor(Number(sec) || 0));
    const d = Math.floor(s / 86400);
    const h = Math.floor((s % 86400) / 3600);
    const m = Math.floor((s % 3600) / 60);
    if (d > 0) return `${d}d ${h}h ${m}m`;
    if (h > 0) return `${h}h ${m}m`;
    return `${m}m`;
  }

  function toast(msg, kind = 'ok') {
    const stack = $('toastStack');
    const el = document.createElement('div');
    el.className = `toast ${kind === 'err' ? 'toast-err' : kind === 'warn' ? 'toast-warn' : ''}`;
    el.textContent = msg;
    stack.appendChild(el);
    setTimeout(() => {
      el.style.opacity = '0';
      el.style.transition = 'opacity 0.25s ease';
      setTimeout(() => el.remove(), 260);
    }, 4200);
  }

  function showBanner(id, kind, html) {
    const el = $(id);
    if (!el) return;
    if (!html) {
      el.classList.add('hidden');
      el.innerHTML = '';
      return;
    }
    el.className = `banner banner-${kind}`;
    el.innerHTML = `<div>${html}</div><button type="button" class="btn btn-ghost btn-sm" data-dismiss="${id}">Dismiss</button>`;
    el.querySelector('[data-dismiss]')?.addEventListener('click', () => el.classList.add('hidden'));
  }

  async function apiGet(url) {
    const res = await fetch(url, { headers: { Accept: 'application/json' } });
    const text = await res.text();
    let json = null;
    try { json = JSON.parse(text); } catch { /* ignore */ }
    if (!res.ok) {
      throw new Error(json?.error || `HTTP ${res.status}: ${text.slice(0, 140)}`);
    }
    return json;
  }

  async function apiPost(url, body) {
    const res = await fetch(url, {
      method: 'POST',
      headers: {
        'Content-Type': 'application/json',
        Accept: 'application/json',
        'X-Molt-Token': TOKEN,
      },
      body: JSON.stringify(body || {}),
    });
    const text = await res.text();
    let json = null;
    try { json = JSON.parse(text); } catch { /* ignore */ }
    if (!res.ok) {
      throw new Error(json?.error || `HTTP ${res.status}: ${text.slice(0, 140)}`);
    }
    return json;
  }

  /* ---------- Confirmation Modal ---------- */

  let modalResolver = null;

  function openConfirmModal({ title, desc, metaLines = [], showTrash = false, trashDefault = false, confirmLabel = 'Confirm', danger = false }) {
    $('modalTitle').textContent = title;
    $('modalDesc').textContent = desc;
    const metaEl = $('modalMeta');
    if (metaLines.length) {
      metaEl.classList.remove('hidden');
      metaEl.innerHTML = metaLines.map((l) => `<div class="mono truncate">${esc(l)}</div>`).join('');
    } else {
      metaEl.classList.add('hidden');
      metaEl.innerHTML = '';
    }
    const trashRow = $('modalTrashRow');
    const trashInput = $('modalTrashToggle');
    if (showTrash) {
      trashRow.classList.remove('hidden');
      trashInput.checked = Boolean(trashDefault);
    } else {
      trashRow.classList.add('hidden');
    }
    const confirmBtn = $('modalConfirmBtn');
    confirmBtn.textContent = confirmLabel;
    confirmBtn.className = danger ? 'btn btn-danger' : 'btn btn-primary';
    $('confirmModal').classList.remove('hidden');

    return new Promise((resolve) => {
      modalResolver = resolve;
    });
  }

  function closeModal(confirmed) {
    $('confirmModal').classList.add('hidden');
    if (modalResolver) {
      const r = modalResolver;
      modalResolver = null;
      r({ confirmed, useTrash: $('modalTrashToggle').checked });
    }
  }

  $('modalCancelBtn').addEventListener('click', () => closeModal(false));
  $('modalCloseBtn').addEventListener('click', () => closeModal(false));
  $('modalConfirmBtn').addEventListener('click', () => closeModal(true));
  $('confirmModal').addEventListener('click', (e) => {
    if (e.target === $('confirmModal')) closeModal(false);
  });
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && !$('confirmModal').classList.contains('hidden')) {
      closeModal(false);
    }
  });

  /* ---------- Navigation ---------- */

  function setSidebarOpen(open) {
    $('sidebar').classList.toggle('open', open);
    $('sidebarBackdrop').classList.toggle('open', open);
  }
  $('sidebarOpen').addEventListener('click', () => setSidebarOpen(true));
  $('sidebarClose').addEventListener('click', () => setSidebarOpen(false));
  $('sidebarBackdrop').addEventListener('click', () => setSidebarOpen(false));

  function switchView(view) {
    if (!VIEW_META[view]) return;
    state.activeView = view;
    setSidebarOpen(false);

    document.querySelectorAll('.nav-item').forEach((btn) => {
      btn.classList.toggle('active', btn.dataset.view === view);
    });
    document.querySelectorAll('.view-panel').forEach((sec) => {
      sec.classList.toggle('active', sec.id === `view-${view}`);
    });
    $('viewTitle').textContent = VIEW_META[view].title;
    $('viewSubtitle').textContent = VIEW_META[view].subtitle;

    syncStatusTimer();

    if (!state.loadedViews.has(view)) {
      state.loadedViews.add(view);
      if (view === 'clean') loadCleanScan();
      else if (view === 'ai') loadAiScan();
      else if (view === 'analyze') loadAnalyze();
      else if (view === 'purge') loadPurgeScan();
      else if (view === 'installers') loadInstallerScan();
      else if (view === 'optimize') loadOptimizeScan();
      else if (view === 'status') loadStatus();
      else if (view === 'history') loadHistoryAndSchedule();
    } else if (view === 'analyze' && state.analyze.currentNode) {
      requestAnimationFrame(() => renderTreemap(state.analyze.currentNode));
    } else if (view === 'status') {
      loadStatus();
    }
  }

  $('navList').addEventListener('click', (e) => {
    const btn = e.target.closest('.nav-item');
    if (btn?.dataset.view) switchView(btn.dataset.view);
  });

  /* ---------- 1. CLEAN VIEW ---------- */

  async function loadCleanScan() {
    if (state.clean.busy) return;
    state.clean.busy = true;
    $('cleanCategories').innerHTML = `<div class="panel-card"><div class="empty-state"><span class="spinner"></span> Scanning profile <strong>${esc(state.clean.profile)}</strong>...</div></div>`;
    try {
      const data = await apiGet(`/api/clean/scan?profile=${encodeURIComponent(state.clean.profile)}`);
      state.clean.data = data;
      state.clean.selected.clear();
      const cats = Array.isArray(data?.categories) ? data.categories : [];
      for (const c of cats) {
        if (!c.review_only && ((c.total_bytes || 0) > 0 || (c.items || []).some((it) => it.is_command))) {
          state.clean.selected.add(c.id);
        }
      }
      renderClean();
    } catch (err) {
      $('cleanCategories').innerHTML = `<div class="panel-card"><div class="empty-state">Failed to scan: ${esc(err.message)}</div></div>`;
      toast(`Clean scan failed: ${err.message}`, 'err');
    } finally {
      state.clean.busy = false;
    }
  }

  function renderClean() {
    const data = state.clean.data;
    const cats = Array.isArray(data?.categories) ? data.categories : [];

    let selBytes = 0;
    let selCount = 0;
    for (const c of cats) {
      if (state.clean.selected.has(c.id)) {
        selBytes += Number(c.total_bytes) || 0;
        selCount++;
      }
    }

    $('cleanTotalBytes').textContent = formatBytes(data?.total_bytes || 0);
    $('cleanTotalFiles').textContent = `${formatNum(data?.total_files || 0)} files across ${cats.length} categories`;
    $('cleanSelectedBytes').textContent = formatBytes(selBytes);
    $('cleanSelectedCats').textContent = `${selCount} ${selCount === 1 ? 'category' : 'categories'} selected`;
    $('cleanScanTime').textContent = data?.elapsed_ms != null ? `Scanned in ${formatDuration(data.elapsed_ms)}` : 'Ready';

    const listEl = $('cleanCategories');
    if (!cats.length) {
      listEl.innerHTML = '<div class="panel-card"><div class="empty-state">No reclaimable categories detected for this profile.</div></div>';
      return;
    }

    listEl.innerHTML = cats.map((cat) => {
      const checked = state.clean.selected.has(cat.id);
      const expanded = state.clean.expanded.has(cat.id);
      const items = Array.isArray(cat.items) ? cat.items : [];
      const itemRows = items.length
        ? items.map((it) => {
            const badges = [];
            if (it.is_command) badges.push('<span class="badge badge-info">Command</span>');
            if (it.review_only) badges.push('<span class="badge badge-warn">Review Only</span>');
            if (it.skipped) badges.push(`<span class="badge badge-muted">Skipped${it.skip_reason ? ': ' + esc(it.skip_reason) : ''}</span>`);
            if (it.cleaned) badges.push('<span class="badge badge-ok">Cleaned</span>');
            if (it.error) badges.push(`<span class="badge badge-err">${esc(it.error)}</span>`);
            return `
              <div class="cat-item-row">
                <div class="cat-item-main">
                  <div class="cat-item-label">${esc(it.label || it.path || it.command_desc || 'Item')} ${badges.join(' ')}</div>
                  <div class="cat-item-path" title="${esc(it.path || it.command_desc || '')}">${esc(it.path || it.command_desc || '')}</div>
                </div>
                <div class="cat-item-right">
                  <div><strong>${formatBytes(it.bytes || 0)}</strong></div>
                  <div class="cat-count">${formatNum(it.files || 0)} files</div>
                </div>
              </div>`;
          }).join('')
        : '<div class="cat-item-row"><div class="cat-item-main"><span class="cat-desc">Nothing reclaimable in this category.</span></div></div>';

      return `
        <div class="cat-card ${checked ? 'selected' : ''} ${expanded ? 'expanded' : ''}" data-cat-id="${esc(cat.id)}">
          <div class="cat-head" data-toggle-expand="${esc(cat.id)}">
            <input type="checkbox" class="cat-check" data-cat-check="${esc(cat.id)}" ${checked ? 'checked' : ''} aria-label="Select ${esc(cat.name || cat.id)}">
            <div class="cat-info">
              <div class="cat-title-row">
                <span class="cat-name">${esc(cat.name || cat.id)}</span>
                <span class="badge badge-muted mono">${esc(cat.id)}</span>
                ${cat.review_only ? '<span class="badge badge-warn">Review Only</span>' : ''}
              </div>
              <div class="cat-desc">${esc(cat.description || '')}</div>
            </div>
            <div class="cat-metrics">
              <div class="cat-size">${formatBytes(cat.total_bytes || 0)}</div>
              <div class="cat-count">${formatNum(cat.file_count || 0)} files · ${items.length} items</div>
            </div>
            <svg class="cat-chevron" viewBox="0 0 24 24" width="18" height="18" fill="none" stroke="currentColor" stroke-width="2"><path d="M9 18l6-6-6-6"/></svg>
          </div>
          <div class="cat-items">${itemRows}</div>
        </div>`;
    }).join('');
  }

  $('cleanCategories').addEventListener('click', (e) => {
    const check = e.target.closest('[data-cat-check]');
    if (check) {
      e.stopPropagation();
      const id = check.dataset.catCheck;
      if (check.checked) state.clean.selected.add(id);
      else state.clean.selected.delete(id);
      renderClean();
      return;
    }
    const head = e.target.closest('[data-toggle-expand]');
    if (head) {
      const id = head.dataset.toggleExpand;
      if (state.clean.expanded.has(id)) state.clean.expanded.delete(id);
      else state.clean.expanded.add(id);
      renderClean();
    }
  });

  $('cleanProfileSeg').addEventListener('click', (e) => {
    const btn = e.target.closest('[data-profile]');
    if (!btn) return;
    state.clean.profile = btn.dataset.profile;
    $('cleanProfileSeg').querySelectorAll('.seg-btn').forEach((b) => b.classList.toggle('active', b === btn));
    showBanner('cleanBanner', 'info', '');
    loadCleanScan();
  });

  $('cleanRescanBtn').addEventListener('click', () => loadCleanScan());

  async function runClean(dryRun) {
    const categories = Array.from(state.clean.selected);
    if (!categories.length) {
      toast('Select at least one category first.', 'warn');
      return;
    }
    let useTrash = $('cleanTrashToggle').checked;
    if (!dryRun) {
      const cats = (state.clean.data?.categories || []).filter((c) => state.clean.selected.has(c.id));
      const estBytes = cats.reduce((a, c) => a + (Number(c.total_bytes) || 0), 0);
      const res = await openConfirmModal({
        title: 'Clean Selected Categories',
        desc: `This will clean ${categories.length} categories (~${formatBytes(estBytes)}) using the "${state.clean.profile}" profile.`,
        metaLines: cats.map((c) => `${c.id}: ${formatBytes(c.total_bytes || 0)} (${formatNum(c.file_count || 0)} files)`),
        showTrash: true,
        trashDefault: useTrash,
        confirmLabel: 'Clean Now',
        danger: true,
      });
      if (!res.confirmed) return;
      useTrash = res.useTrash;
      $('cleanTrashToggle').checked = useTrash;
    }

    state.clean.busy = true;
    $('cleanDryRunBtn').disabled = true;
    $('cleanRunBtn').disabled = true;
    try {
      const result = await apiPost('/api/clean/run', {
        profile: state.clean.profile,
        categories,
        use_trash: useTrash,
        dry_run: dryRun,
      });
      state.clean.data = result;
      const freed = Number(result?.freed_bytes ?? result?.total_bytes ?? 0);
      $('cleanLastFreed').textContent = dryRun ? `~${formatBytes(result?.total_bytes || 0)} (dry-run)` : formatBytes(freed);
      renderClean();
      if (dryRun) {
        showBanner('cleanBanner', 'info', `<strong>Dry-Run Preview:</strong> Would reclaim approximately <strong>${formatBytes(result?.total_bytes || 0)}</strong> across ${categories.length} categories. No files were modified.`);
      } else {
        showBanner('cleanBanner', 'ok', `<strong>Cleanup complete:</strong> Reclaimed <strong>${formatBytes(freed)}</strong>${useTrash ? ' (moved to Trash)' : ''} in ${formatDuration(result?.elapsed_ms || 0)}.`);
        toast(`Reclaimed ${formatBytes(freed)}`);
      }
    } catch (err) {
      showBanner('cleanBanner', 'err', `<strong>Cleanup failed:</strong> ${esc(err.message)}`);
      toast(err.message, 'err');
    } finally {
      state.clean.busy = false;
      $('cleanDryRunBtn').disabled = false;
      $('cleanRunBtn').disabled = false;
    }
  }

  $('cleanDryRunBtn').addEventListener('click', () => runClean(true));
  $('cleanRunBtn').addEventListener('click', () => runClean(false));

  /* ---------- 2. AI CARE VIEW ---------- */

  function normalizeAiData(data) {
    if (!data) return { safe: [], review: [] };
    if (Array.isArray(data.items)) {
      return {
        safe: data.items.filter((i) => Boolean(i.safe_to_clean)),
        review: data.items.filter((i) => !i.safe_to_clean),
      };
    }
    const safe = Array.isArray(data.safe_to_clean) ? data.safe_to_clean : (Array.isArray(data.safe_items) ? data.safe_items : []);
    const review = Array.isArray(data.manage_separately) ? data.manage_separately : (Array.isArray(data.review_only) ? data.review_only : (Array.isArray(data.review_items) ? data.review_items : []));
    return { safe, review };
  }

  async function loadAiScan() {
    if (state.ai.busy) return;
    state.ai.busy = true;
    $('aiSafeList').innerHTML = '<div class="empty-state"><span class="spinner"></span> Auditing AI tool directories...</div>';
    $('aiReviewList').innerHTML = '';
    try {
      const data = await apiGet('/api/ai/scan');
      state.ai.data = data;
      const { safe } = normalizeAiData(data);
      state.ai.selectedTools = new Set(safe.map((i) => i.tool).filter(Boolean));
      renderAi();
    } catch (err) {
      $('aiSafeList').innerHTML = `<div class="empty-state">Failed to scan AI tools: ${esc(err.message)}</div>`;
      toast(`AI scan failed: ${err.message}`, 'err');
    } finally {
      state.ai.busy = false;
    }
  }

  function renderAi() {
    const { safe, review } = normalizeAiData(state.ai.data);
    const allItems = [...safe, ...review];
    const tools = Array.from(new Set(allItems.map((i) => i.tool).filter(Boolean)));
    const filter = state.ai.toolFilter;

    $('aiToolFilters').innerHTML = [
      `<button type="button" class="chip ${filter === 'all' ? 'active' : ''}" data-ai-tool="all">All (${allItems.length})</button>`,
      ...tools.map((t) => `<button type="button" class="chip ${filter === t ? 'active' : ''}" data-ai-tool="${esc(t)}">${esc(t)}</button>`),
    ].join('');

    const filtSafe = filter === 'all' ? safe : safe.filter((i) => i.tool === filter);
    const filtReview = filter === 'all' ? review : review.filter((i) => i.tool === filter);

    const safeBytes = filtSafe.reduce((a, i) => a + (Number(i.bytes) || 0), 0);
    const revBytes = filtReview.reduce((a, i) => a + (Number(i.bytes) || 0), 0);

    $('aiSafeBytes').textContent = formatBytes(safeBytes);
    $('aiSafeCount').textContent = `${filtSafe.length} safe cache items`;
    $('aiReviewBytes').textContent = formatBytes(revBytes);
    $('aiReviewCount').textContent = `${filtReview.length} preserved items`;
    $('aiToolCount').textContent = String(tools.length);

    $('aiSafeList').innerHTML = filtSafe.length
      ? filtSafe.map((it) => `
        <div class="item-card">
          <div class="item-card-top">
            <div class="item-card-title">
              <span class="badge badge-violet">${esc(it.tool || 'ai')}</span>
              <span>${esc(it.label || it.path)}</span>
            </div>
            <span class="item-card-size accent-emerald">${formatBytes(it.bytes || 0)}</span>
          </div>
          <div class="item-card-path">${esc(it.path || '')}</div>
          ${it.note ? `<div class="item-card-note">${esc(it.note)}</div>` : ''}
          <div class="item-card-foot">
            <span>${formatNum(it.files || 0)} files</span>
            ${it.cleaned ? '<span class="badge badge-ok">Cleaned</span>' : (it.error ? `<span class="badge badge-err">${esc(it.error)}</span>` : '<span class="badge badge-ok">Safe Cache</span>')}
          </div>
        </div>`).join('')
      : '<div class="panel-card"><div class="empty-state">No safe-to-clean AI caches found for this filter.</div></div>';

    $('aiReviewList').innerHTML = filtReview.length
      ? filtReview.map((it) => `
        <div class="item-card review-card">
          <div class="item-card-top">
            <div class="item-card-title">
              <span class="badge badge-warn">${esc(it.tool || 'ai')}</span>
              <span>${esc(it.label || it.path)}</span>
            </div>
            <span class="item-card-size accent-amber">${formatBytes(it.bytes || 0)}</span>
          </div>
          <div class="item-card-path">${esc(it.path || '')}</div>
          ${it.note ? `<div class="item-card-note">${esc(it.note)}</div>` : ''}
          <div class="item-card-foot">
            <span>${formatNum(it.files || 0)} files</span>
            <span class="badge badge-muted">Protected / Review Only</span>
          </div>
        </div>`).join('')
      : '<div class="panel-card"><div class="empty-state">No review-only AI data found for this filter.</div></div>';
  }

  $('aiToolFilters').addEventListener('click', (e) => {
    const btn = e.target.closest('[data-ai-tool]');
    if (!btn) return;
    state.ai.toolFilter = btn.dataset.aiTool;
    renderAi();
  });

  $('aiRescanBtn').addEventListener('click', () => loadAiScan());

  async function runAiClean(dryRun) {
    const { safe } = normalizeAiData(state.ai.data);
    const includes = state.ai.toolFilter === 'all' ? [] : [state.ai.toolFilter];
    const targetItems = state.ai.toolFilter === 'all' ? safe : safe.filter((i) => i.tool === state.ai.toolFilter);
    if (!targetItems.length) {
      toast('No safe AI cache items to clean.', 'warn');
      return;
    }

    let useTrash = $('aiTrashToggle').checked;
    if (!dryRun) {
      const est = targetItems.reduce((a, i) => a + (Number(i.bytes) || 0), 0);
      const res = await openConfirmModal({
        title: 'Clean Safe AI Caches',
        desc: `Clean ${targetItems.length} safe AI cache items (~${formatBytes(est)}). Review-only directories, active sessions, and databases are never touched.`,
        metaLines: targetItems.map((i) => `[${i.tool}] ${i.label || i.path}: ${formatBytes(i.bytes || 0)}`),
        showTrash: true,
        trashDefault: useTrash,
        confirmLabel: 'Clean Safe Caches',
        danger: true,
      });
      if (!res.confirmed) return;
      useTrash = res.useTrash;
      $('aiTrashToggle').checked = useTrash;
    }

    state.ai.busy = true;
    try {
      const result = await apiPost('/api/ai/run', { includes, use_trash: useTrash, dry_run: dryRun });
      state.ai.data = result;
      renderAi();
      const freed = Number(result?.freed_bytes ?? targetItems.reduce((a, i) => a + (Number(i.bytes) || 0), 0));
      if (dryRun) {
        showBanner('aiBanner', 'info', `<strong>Dry-Run Preview:</strong> Would clean ${targetItems.length} safe AI cache items (~${formatBytes(freed)}).`);
      } else {
        showBanner('aiBanner', 'ok', `<strong>AI Care complete:</strong> Reclaimed <strong>${formatBytes(freed)}</strong>${useTrash ? ' (moved to Trash)' : ''}.`);
        toast(`Reclaimed ${formatBytes(freed)} from AI caches`);
      }
    } catch (err) {
      showBanner('aiBanner', 'err', `<strong>AI Care failed:</strong> ${esc(err.message)}`);
      toast(err.message, 'err');
    } finally {
      state.ai.busy = false;
    }
  }

  $('aiDryRunBtn').addEventListener('click', () => runAiClean(true));
  $('aiRunBtn').addEventListener('click', () => runAiClean(false));

  /* ---------- 3. ANALYZE VIEW & SQUARIFIED TREEMAP ---------- */

  async function loadAnalyze(targetPath) {
    if (state.analyze.busy) return;
    state.analyze.busy = true;
    const pathVal = targetPath !== undefined ? targetPath : $('analyzePathInput').value.trim();
    const depth = Number($('analyzeDepthSelect').value) || 2;
    const diff = $('analyzeDiffToggle').checked;
    state.analyze.depth = depth;
    state.analyze.diff = diff;

    $('analyzeTableBody').innerHTML = '<tr><td colspan="6" class="empty-state"><span class="spinner"></span> Scanning filesystem tree...</td></tr>';
    $('treemapSvg').innerHTML = '';

    try {
      const params = new URLSearchParams();
      if (pathVal) params.set('path', pathVal);
      params.set('depth', String(depth));
      params.set('top', '50');
      if (diff) params.set('diff', '1');
      const data = await apiGet(`/api/analyze?${params.toString()}`);
      state.analyze.data = data;
      state.analyze.rootPath = data.root || pathVal || '/';
      $('analyzePathInput').value = state.analyze.rootPath;

      const rootNode = {
        name: state.analyze.rootPath,
        path: state.analyze.rootPath,
        bytes: Number(data.total_bytes) || 0,
        files: Number(data.total_files) || 0,
        is_dir: true,
        children: Array.isArray(data.children) ? data.children : [],
      };
      state.analyze.currentNode = rootNode;
      state.analyze.trail = [rootNode];
      renderAnalyze();
    } catch (err) {
      $('analyzeTableBody').innerHTML = `<tr><td colspan="6" class="empty-state">Analyze failed: ${esc(err.message)}</td></tr>`;
      toast(`Analyze failed: ${err.message}`, 'err');
    } finally {
      state.analyze.busy = false;
    }
  }

  function drillIntoNode(node) {
    if (!node || !node.is_dir) return;
    if (Array.isArray(node.children) && node.children.length > 0) {
      state.analyze.currentNode = node;
      state.analyze.trail.push(node);
      $('analyzePathInput').value = node.path;
      renderAnalyze();
    } else if (node.path) {
      loadAnalyze(node.path);
    }
  }

  function renderAnalyze() {
    const data = state.analyze.data;
    const node = state.analyze.currentNode;
    if (!node) return;

    // Breadcrumbs: combine filesystem parent jumps + in-memory trail
    const fullPath = node.path || '/';
    const segs = fullPath === '/' ? [''] : fullPath.split('/');
    const crumbs = [];
    let acc = '';
    for (let i = 0; i < segs.length; i++) {
      if (i === 0) {
        acc = '/';
        crumbs.push({ label: '/', path: '/' });
      } else if (segs[i]) {
        acc = acc === '/' ? `/${segs[i]}` : `${acc}/${segs[i]}`;
        crumbs.push({ label: segs[i], path: acc });
      }
    }
    $('analyzeBreadcrumbs').innerHTML = crumbs.map((c, idx) => {
      const isLast = idx === crumbs.length - 1;
      return `${idx > 0 ? '<span class="crumb-sep">/</span>' : ''}<button type="button" class="crumb-btn ${isLast ? 'current' : ''}" data-crumb-path="${esc(c.path)}">${esc(c.label)}</button>`;
    }).join('');

    $('analyzeStats').innerHTML = `
      <span>Total: <strong>${formatBytes(node.bytes || 0)}</strong></span>
      <span>Files: <strong>${formatNum(node.files || data?.total_files || 0)}</strong></span>
      ${data?.elapsed_ms != null ? `<span>Scan: <strong>${formatDuration(data.elapsed_ms)}</strong></span>` : ''}
      ${data?.incomplete ? '<span class="badge badge-warn">Partial (permissions)</span>' : ''}
    `;

    const children = (Array.isArray(node.children) ? node.children : [])
      .slice()
      .sort((a, b) => (Number(b.bytes) || 0) - (Number(a.bytes) || 0));

    const parentBytes = Number(node.bytes) || children.reduce((a, c) => a + (Number(c.bytes) || 0), 0) || 1;

    renderTreemap({ ...node, bytes: parentBytes, children });

    const tbody = $('analyzeTableBody');
    if (!children.length) {
      tbody.innerHTML = '<tr><td colspan="6" class="empty-state">Directory is empty or has no readable entries.</td></tr>';
      return;
    }

    tbody.innerHTML = children.map((child, idx) => {
      const share = child.pct != null ? Number(child.pct) : ((Number(child.bytes) || 0) / parentBytes) * 100;
      const delta = child.delta_bytes;
      let deltaHtml = '<span style="color:var(--text-dim)">--</span>';
      if (delta != null && Number(delta) !== 0) {
        const d = Number(delta);
        deltaHtml = `<span class="${d > 0 ? 'accent-rose' : 'accent-emerald'}">${d > 0 ? '+' : ''}${formatBytes(d)}</span>`;
      } else if (state.analyze.diff && delta === 0) {
        deltaHtml = '<span style="color:var(--text-dim)">0 B</span>';
      }
      return `
        <tr class="${child.is_dir ? 'clickable' : ''}" data-child-idx="${idx}">
          <td class="mono"><strong>${esc(child.name || child.path)}</strong>${child.is_dir ? '/' : ''}</td>
          <td>${child.is_dir ? '<span class="badge badge-info">Dir</span>' : '<span class="badge badge-muted">File</span>'}</td>
          <td class="num"><strong>${formatBytes(child.bytes || 0)}</strong></td>
          <td class="bar-col">
            <div class="share-bar">
              <div class="share-track"><div class="share-fill" style="width:${Math.min(100, Math.max(0.5, share)).toFixed(1)}%"></div></div>
              <span class="share-pct">${share.toFixed(1)}%</span>
            </div>
          </td>
          <td class="num">${formatNum(child.files || 0)}</td>
          <td class="num">${deltaHtml}</td>
        </tr>`;
    }).join('');
    state.analyze._renderedChildren = children;
  }

  /* Squarified Treemap Algorithm (Bruls, Huizing, van Wijk) */
  function squarify(items, x, y, w, h) {
    const rects = [];
    const total = items.reduce((s, it) => s + it._val, 0);
    if (total <= 0 || w <= 0 || h <= 0) return rects;

    const areaScale = (w * h) / total;
    const scaled = items.map((it) => ({ ...it, _area: it._val * areaScale }));

    let rx = x;
    let ry = y;
    let rw = w;
    let rh = h;
    let row = [];

    const worstRatio = (r, side) => {
      if (!r.length || side <= 0) return Infinity;
      const sum = r.reduce((s, it) => s + it._area, 0);
      let maxA = 0;
      let minA = Infinity;
      for (const it of r) {
        if (it._area > maxA) maxA = it._area;
        if (it._area < minA) minA = it._area;
      }
      if (minA <= 0) return Infinity;
      const s2 = side * side;
      return Math.max((s2 * maxA) / (sum * sum), (sum * sum) / (s2 * minA));
    };

    const layoutRow = (r) => {
      const sum = r.reduce((s, it) => s + it._area, 0);
      if (sum <= 0) return;
      if (rw >= rh) {
        const colW = sum / rh;
        let cy = ry;
        for (const it of r) {
          const ch = it._area / colW;
          rects.push({ item: it, x: rx, y: cy, w: colW, h: ch });
          cy += ch;
        }
        rx += colW;
        rw -= colW;
      } else {
        const rowH = sum / rw;
        let cx = rx;
        for (const it of r) {
          const cw = it._area / rowH;
          rects.push({ item: it, x: cx, y: ry, w: cw, h: rowH });
          cx += cw;
        }
        ry += rowH;
        rh -= rowH;
      }
    };

    for (const it of scaled) {
      const side = Math.min(rw, rh);
      if (!row.length) {
        row.push(it);
      } else {
        const curWorst = worstRatio(row, side);
        const nextWorst = worstRatio([...row, it], side);
        if (nextWorst <= curWorst) {
          row.push(it);
        } else {
          layoutRow(row);
          row = [it];
        }
      }
    }
    if (row.length) layoutRow(row);
    return rects;
  }

  function renderTreemap(node) {
    const svg = $('treemapSvg');
    const wrap = $('treemapWrap');
    const rect = wrap.getBoundingClientRect();
    const width = Math.max(300, Math.floor(rect.width - 24));
    const height = Math.max(240, Math.floor(rect.height - 24));
    svg.setAttribute('viewBox', `0 0 ${width} ${height}`);

    const children = (node.children || []).filter((c) => (Number(c.bytes) || 0) > 0);
    if (!children.length) {
      svg.innerHTML = `<text x="${width / 2}" y="${height / 2}" text-anchor="middle" fill="#64748b" font-size="14">No sized entries to display</text>`;
      return;
    }

    const total = children.reduce((s, c) => s + (Number(c.bytes) || 0), 0);
    const prepared = children.slice(0, 48).map((c, idx) => ({
      ...c,
      _val: Number(c.bytes) || 0,
      _color: TREEMAP_COLORS[idx % TREEMAP_COLORS.length],
    }));
    if (children.length > 48) {
      const rest = children.slice(48);
      const restBytes = rest.reduce((s, c) => s + (Number(c.bytes) || 0), 0);
      if (restBytes > 0) {
        prepared.push({
          name: `+${rest.length} other items`,
          path: node.path,
          bytes: restBytes,
          files: rest.reduce((s, c) => s + (Number(c.files) || 0), 0),
          is_dir: false,
          _val: restBytes,
          _color: '#334155',
        });
      }
    }

    const tiles = squarify(prepared, 0, 0, width, height);
    state.analyze._tiles = tiles;
    state.analyze._tileTotal = total;

    const svgParts = tiles.map((t, idx) => {
      const pad = 1.5;
      const x = t.x + pad;
      const y = t.y + pad;
      const w = Math.max(0, t.w - pad * 2);
      const h = Math.max(0, t.h - pad * 2);
      if (w < 1 || h < 1) return '';
      const label = `${t.item.name}${t.item.is_dir ? '/' : ''}`;
      const sizeStr = formatBytes(t.item.bytes || 0);
      const showName = w > 54 && h > 24;
      const showSize = w > 54 && h > 42;
      const maxChars = Math.max(4, Math.floor((w - 12) / 7.2));
      const clipped = label.length > maxChars ? `${label.slice(0, maxChars - 1)}…` : label;

      return `
        <g class="tm-tile ${t.item.is_dir ? '' : 'file-tile'}" data-tile-idx="${idx}">
          <rect x="${x.toFixed(1)}" y="${y.toFixed(1)}" width="${w.toFixed(1)}" height="${h.toFixed(1)}" rx="5" fill="${t.item._color}" fill-opacity="0.86" stroke="#080a0f" stroke-width="1"/>
          ${showName ? `<text x="${(x + 7).toFixed(1)}" y="${(y + 18).toFixed(1)}" fill="#f8fafc" font-size="12" font-weight="600" style="pointer-events:none">${esc(clipped)}</text>` : ''}
          ${showSize ? `<text x="${(x + 7).toFixed(1)}" y="${(y + 34).toFixed(1)}" fill="rgba(248,250,252,0.82)" font-size="11" style="pointer-events:none">${esc(sizeStr)}</text>` : ''}
        </g>`;
    });
    svg.innerHTML = svgParts.join('');
  }

  const tooltip = $('treemapTooltip');
  $('treemapSvg').addEventListener('mousemove', (e) => {
    const g = e.target.closest('.tm-tile');
    if (!g) {
      tooltip.classList.add('hidden');
      return;
    }
    const tile = state.analyze._tiles?.[Number(g.dataset.tileIdx)];
    if (!tile) return;
    const it = tile.item;
    const pct = state.analyze._tileTotal ? ((Number(it.bytes) || 0) / state.analyze._tileTotal) * 100 : 0;
    tooltip.innerHTML = `
      <div class="tt-name">${esc(it.name)}${it.is_dir ? '/' : ''}</div>
      <div class="tt-path">${esc(it.path || '')}</div>
      <div class="tt-meta">
        <span><strong>${formatBytes(it.bytes || 0)}</strong></span>
        <span>${pct.toFixed(1)}%</span>
        <span>${formatNum(it.files || 0)} files</span>
      </div>`;
    tooltip.classList.remove('hidden');
    const tx = Math.min(window.innerWidth - 350, e.clientX + 14);
    const ty = Math.min(window.innerHeight - 100, e.clientY + 14);
    tooltip.style.left = `${Math.max(8, tx)}px`;
    tooltip.style.top = `${Math.max(8, ty)}px`;
  });

  $('treemapSvg').addEventListener('mouseleave', () => tooltip.classList.add('hidden'));

  $('treemapSvg').addEventListener('click', (e) => {
    const g = e.target.closest('.tm-tile');
    if (!g) return;
    const tile = state.analyze._tiles?.[Number(g.dataset.tileIdx)];
    if (tile?.item?.is_dir) {
      tooltip.classList.add('hidden');
      drillIntoNode(tile.item);
    }
  });

  $('analyzeTableBody').addEventListener('click', (e) => {
    const tr = e.target.closest('tr[data-child-idx]');
    if (!tr) return;
    const child = state.analyze._renderedChildren?.[Number(tr.dataset.childIdx)];
    if (child?.is_dir) drillIntoNode(child);
  });

  $('analyzeBreadcrumbs').addEventListener('click', (e) => {
    const btn = e.target.closest('[data-crumb-path]');
    if (!btn) return;
    const target = btn.dataset.crumbPath;
    const idx = state.analyze.trail.findIndex((n) => n.path === target);
    if (idx >= 0) {
      state.analyze.trail = state.analyze.trail.slice(0, idx + 1);
      state.analyze.currentNode = state.analyze.trail[idx];
      $('analyzePathInput').value = target;
      renderAnalyze();
    } else {
      loadAnalyze(target);
    }
  });

  $('analyzeForm').addEventListener('submit', (e) => {
    e.preventDefault();
    loadAnalyze($('analyzePathInput').value.trim());
  });

  $('analyzeQuickJumps').addEventListener('click', (e) => {
    const btn = e.target.closest('[data-path]');
    if (!btn) return;
    $('analyzePathInput').value = btn.dataset.path;
    loadAnalyze(btn.dataset.path);
  });

  window.addEventListener('resize', () => {
    if (state.activeView === 'analyze' && state.analyze.currentNode) {
      renderTreemap(state.analyze.currentNode);
    }
  });

  /* ---------- 4. PURGE VIEW ---------- */

  function isPurgeEligible(item) {
    return !item.protected_skip && !item.review_only && !item.recent && !item.cleaned;
  }

  async function loadPurgeScan() {
    if (state.purge.busy) return;
    state.purge.busy = true;
    const minAge = Number($('purgeMinAge').value) || 7;
    $('purgeTableBody').innerHTML = '<tr><td colspan="7" class="empty-state"><span class="spinner"></span> Scanning project build artifacts...</td></tr>';
    try {
      const data = await apiGet(`/api/purge/scan?min_age=${encodeURIComponent(minAge)}`);
      state.purge.data = data;
      state.purge.selected.clear();
      const items = Array.isArray(data?.items) ? data.items : [];
      for (const it of items) {
        if (isPurgeEligible(it)) state.purge.selected.add(it.path);
      }
      renderPurge();
    } catch (err) {
      $('purgeTableBody').innerHTML = `<tr><td colspan="7" class="empty-state">Purge scan failed: ${esc(err.message)}</td></tr>`;
      toast(`Purge scan failed: ${err.message}`, 'err');
    } finally {
      state.purge.busy = false;
    }
  }

  function renderPurge() {
    const items = Array.isArray(state.purge.data?.items) ? state.purge.data.items : [];
    const totalBytes = items.reduce((a, i) => a + (Number(i.bytes) || 0), 0);
    const selItems = items.filter((i) => state.purge.selected.has(i.path));
    const selBytes = selItems.reduce((a, i) => a + (Number(i.bytes) || 0), 0);

    $('purgeFoundBytes').textContent = formatBytes(totalBytes);
    $('purgeFoundCount').textContent = `${items.length} artifact directories`;
    $('purgeSelectedBytes').textContent = formatBytes(selBytes);
    $('purgeSelectedCount').textContent = `${selItems.length} selected`;

    const tbody = $('purgeTableBody');
    if (!items.length) {
      tbody.innerHTML = '<tr><td colspan="7" class="empty-state">No build artifacts found in configured project roots.</td></tr>';
      return;
    }

    tbody.innerHTML = items.map((it) => {
      const disabled = Boolean(it.protected_skip || it.cleaned);
      const checked = state.purge.selected.has(it.path);
      const badges = [];
      if (it.cleaned) badges.push('<span class="badge badge-ok">Cleaned</span>');
      else if (it.protected_skip) badges.push(`<span class="badge badge-err">Protected${it.skip_reason ? ': ' + esc(it.skip_reason) : ''}</span>`);
      else if (it.review_only) badges.push('<span class="badge badge-warn">Review Only</span>');
      else if (it.recent) badges.push('<span class="badge badge-info">Recent</span>');
      else badges.push('<span class="badge badge-ok">Eligible</span>');

      return `
        <tr>
          <td class="check-col">
            <input type="checkbox" class="cat-check" data-purge-path="${esc(it.path)}" ${checked ? 'checked' : ''} ${disabled ? 'disabled' : ''}>
          </td>
          <td class="mono"><strong>${esc(it.artifact_name || '')}</strong></td>
          <td class="mono" style="max-width:360px"><div class="truncate" title="${esc(it.path)}">${esc(it.path)}</div></td>
          <td>${badges.join(' ')}</td>
          <td class="num">${Number(it.age_days) || 0}d</td>
          <td class="num">${formatNum(it.files || 0)}</td>
          <td class="num"><strong>${formatBytes(it.bytes || 0)}</strong></td>
        </tr>`;
    }).join('');
  }

  $('purgeTableBody').addEventListener('change', (e) => {
    const cb = e.target.closest('[data-purge-path]');
    if (!cb) return;
    if (cb.checked) state.purge.selected.add(cb.dataset.purgePath);
    else state.purge.selected.delete(cb.dataset.purgePath);
    renderPurge();
  });

  $('purgeCheckAll').addEventListener('change', (e) => {
    const items = Array.isArray(state.purge.data?.items) ? state.purge.data.items : [];
    state.purge.selected.clear();
    if (e.target.checked) {
      for (const it of items) {
        if (!it.protected_skip && !it.cleaned) state.purge.selected.add(it.path);
      }
    }
    renderPurge();
  });

  $('purgeSelectEligibleBtn').addEventListener('click', () => {
    const items = Array.isArray(state.purge.data?.items) ? state.purge.data.items : [];
    state.purge.selected.clear();
    for (const it of items) {
      if (isPurgeEligible(it)) state.purge.selected.add(it.path);
    }
    renderPurge();
  });

  $('purgeSelectNoneBtn').addEventListener('click', () => {
    state.purge.selected.clear();
    $('purgeCheckAll').checked = false;
    renderPurge();
  });

  $('purgeRescanBtn').addEventListener('click', () => loadPurgeScan());

  async function runPurge(dryRun) {
    const paths = Array.from(state.purge.selected);
    if (!paths.length) {
      toast('Select at least one artifact to purge.', 'warn');
      return;
    }
    let useTrash = $('purgeTrashToggle').checked;
    if (!dryRun) {
      const items = (state.purge.data?.items || []).filter((i) => state.purge.selected.has(i.path));
      const est = items.reduce((a, i) => a + (Number(i.bytes) || 0), 0);
      const res = await openConfirmModal({
        title: 'Purge Build Artifacts',
        desc: `Remove ${paths.length} artifact directories (~${formatBytes(est)}).`,
        metaLines: items.map((i) => `${i.path} (${formatBytes(i.bytes || 0)})`),
        showTrash: true,
        trashDefault: useTrash,
        confirmLabel: 'Purge Selected',
        danger: true,
      });
      if (!res.confirmed) return;
      useTrash = res.useTrash;
      $('purgeTrashToggle').checked = useTrash;
    }

    state.purge.busy = true;
    try {
      const result = await apiPost('/api/purge/run', { paths, use_trash: useTrash, dry_run: dryRun });
      state.purge.data = result;
      if (!dryRun) state.purge.selected.clear();
      renderPurge();
      const freed = Number(result?.freed_bytes ?? 0);
      if (dryRun) {
        showBanner('purgeBanner', 'info', `<strong>Dry-Run Preview:</strong> Verified ${paths.length} artifact directories. No files deleted.`);
      } else {
        showBanner('purgeBanner', 'ok', `<strong>Purge complete:</strong> Reclaimed <strong>${formatBytes(freed)}</strong>.`);
        toast(`Purged ${formatBytes(freed)}`);
      }
    } catch (err) {
      showBanner('purgeBanner', 'err', `<strong>Purge failed:</strong> ${esc(err.message)}`);
      toast(err.message, 'err');
    } finally {
      state.purge.busy = false;
    }
  }

  $('purgeDryRunBtn').addEventListener('click', () => runPurge(true));
  $('purgeRunBtn').addEventListener('click', () => runPurge(false));

  /* ---------- 5. INSTALLERS VIEW ---------- */

  async function loadInstallerScan() {
    if (state.installers.busy) return;
    state.installers.busy = true;
    const minAge = Number($('installerMinAge').value) || 14;
    $('installerTableBody').innerHTML = '<tr><td colspan="6" class="empty-state"><span class="spinner"></span> Scanning installer archives...</td></tr>';
    try {
      const data = await apiGet(`/api/installer/scan?min_age=${encodeURIComponent(minAge)}`);
      state.installers.data = data;
      state.installers.selected.clear();
      const items = Array.isArray(data?.items) ? data.items : [];
      for (const it of items) {
        if (it.selected_default && !it.cleaned) state.installers.selected.add(it.path);
      }
      renderInstallers();
    } catch (err) {
      $('installerTableBody').innerHTML = `<tr><td colspan="6" class="empty-state">Installer scan failed: ${esc(err.message)}</td></tr>`;
      toast(`Installer scan failed: ${err.message}`, 'err');
    } finally {
      state.installers.busy = false;
    }
  }

  function renderInstallers() {
    const items = Array.isArray(state.installers.data?.items) ? state.installers.data.items : [];
    const totalBytes = items.reduce((a, i) => a + (Number(i.bytes) || 0), 0);
    const selItems = items.filter((i) => state.installers.selected.has(i.path));
    const selBytes = selItems.reduce((a, i) => a + (Number(i.bytes) || 0), 0);

    $('installerTotalBytes').textContent = formatBytes(totalBytes);
    $('installerTotalCount').textContent = `${items.length} installer files`;
    $('installerSelectedBytes').textContent = formatBytes(selBytes);
    $('installerSelectedCount').textContent = `${selItems.length} selected`;

    const tbody = $('installerTableBody');
    if (!items.length) {
      tbody.innerHTML = '<tr><td colspan="6" class="empty-state">No installer packages found in Downloads, Desktop, Homebrew, or APT cache.</td></tr>';
      return;
    }

    tbody.innerHTML = items.map((it) => {
      const checked = state.installers.selected.has(it.path);
      return `
        <tr>
          <td class="check-col">
            <input type="checkbox" class="cat-check" data-inst-path="${esc(it.path)}" ${checked ? 'checked' : ''} ${it.cleaned ? 'disabled' : ''}>
          </td>
          <td><strong>${esc(it.name || '')}</strong> ${it.cleaned ? '<span class="badge badge-ok">Removed</span>' : ''}</td>
          <td><span class="badge badge-info">${esc(it.source || 'Local')}</span></td>
          <td class="mono" style="max-width:360px"><div class="truncate" title="${esc(it.path)}">${esc(it.path)}</div></td>
          <td class="num">${Number(it.age_days) || 0}d</td>
          <td class="num"><strong>${formatBytes(it.bytes || 0)}</strong></td>
        </tr>`;
    }).join('');
  }

  $('installerTableBody').addEventListener('change', (e) => {
    const cb = e.target.closest('[data-inst-path]');
    if (!cb) return;
    if (cb.checked) state.installers.selected.add(cb.dataset.instPath);
    else state.installers.selected.delete(cb.dataset.instPath);
    renderInstallers();
  });

  $('installerCheckAll').addEventListener('change', (e) => {
    const items = Array.isArray(state.installers.data?.items) ? state.installers.data.items : [];
    state.installers.selected.clear();
    if (e.target.checked) {
      for (const it of items) {
        if (!it.cleaned) state.installers.selected.add(it.path);
      }
    }
    renderInstallers();
  });

  $('installerSelectOldBtn').addEventListener('click', () => {
    const items = Array.isArray(state.installers.data?.items) ? state.installers.data.items : [];
    state.installers.selected.clear();
    for (const it of items) {
      if (it.selected_default && !it.cleaned) state.installers.selected.add(it.path);
    }
    renderInstallers();
  });

  $('installerSelectNoneBtn').addEventListener('click', () => {
    state.installers.selected.clear();
    $('installerCheckAll').checked = false;
    renderInstallers();
  });

  $('installerRescanBtn').addEventListener('click', () => loadInstallerScan());

  async function runInstallerClean(dryRun) {
    const paths = Array.from(state.installers.selected);
    if (!paths.length) {
      toast('Select at least one installer file.', 'warn');
      return;
    }
    let useTrash = $('installerTrashToggle').checked;
    if (!dryRun) {
      const items = (state.installers.data?.items || []).filter((i) => state.installers.selected.has(i.path));
      const est = items.reduce((a, i) => a + (Number(i.bytes) || 0), 0);
      const res = await openConfirmModal({
        title: 'Remove Selected Installers',
        desc: `Remove ${paths.length} installer files (~${formatBytes(est)}).`,
        metaLines: items.map((i) => `${i.name}: ${formatBytes(i.bytes || 0)}`),
        showTrash: true,
        trashDefault: useTrash,
        confirmLabel: 'Remove Selected',
        danger: true,
      });
      if (!res.confirmed) return;
      useTrash = res.useTrash;
      $('installerTrashToggle').checked = useTrash;
    }

    state.installers.busy = true;
    try {
      const result = await apiPost('/api/installer/run', { paths, use_trash: useTrash, dry_run: dryRun });
      state.installers.data = result;
      if (!dryRun) state.installers.selected.clear();
      renderInstallers();
      const freed = Number(result?.freed_bytes ?? 0);
      if (dryRun) {
        showBanner('installerBanner', 'info', `<strong>Dry-Run Preview:</strong> Would remove ${paths.length} installer files.`);
      } else {
        showBanner('installerBanner', 'ok', `<strong>Installers cleaned:</strong> Reclaimed <strong>${formatBytes(freed)}</strong>.`);
        toast(`Reclaimed ${formatBytes(freed)}`);
      }
    } catch (err) {
      showBanner('installerBanner', 'err', `<strong>Installer cleanup failed:</strong> ${esc(err.message)}`);
      toast(err.message, 'err');
    } finally {
      state.installers.busy = false;
    }
  }

  $('installerDryRunBtn').addEventListener('click', () => runInstallerClean(true));
  $('installerRunBtn').addEventListener('click', () => runInstallerClean(false));

  /* ---------- 6. OPTIMIZE VIEW ---------- */

  async function loadOptimizeScan() {
    if (state.optimize.busy) return;
    state.optimize.busy = true;
    const safeOnly = $('optimizeSafeToggle').checked ? '1' : '0';
    $('optimizeTaskList').innerHTML = '<div class="empty-state"><span class="spinner"></span> Inspecting optimization tasks...</div>';
    try {
      const data = await apiGet(`/api/optimize/scan?safe_only=${safeOnly}`);
      state.optimize.data = data;
      renderOptimize();
    } catch (err) {
      $('optimizeTaskList').innerHTML = `<div class="empty-state">Failed to load optimization tasks: ${esc(err.message)}</div>`;
      toast(`Optimize scan failed: ${err.message}`, 'err');
    } finally {
      state.optimize.busy = false;
    }
  }

  function renderOptimize() {
    const tasks = Array.isArray(state.optimize.data?.tasks)
      ? state.optimize.data.tasks
      : (Array.isArray(state.optimize.data?.items) ? state.optimize.data.items : []);
    const el = $('optimizeTaskList');
    if (!tasks.length) {
      el.innerHTML = '<div class="panel-card"><div class="empty-state">No optimization tasks reported.</div></div>';
      return;
    }
    el.innerHTML = tasks.map((t) => {
      const statusBadge = t.ran
        ? (t.ok ? '<span class="badge badge-ok">Completed</span>' : '<span class="badge badge-err">Failed</span>')
        : (t.available ? '<span class="badge badge-info">Ready</span>' : '<span class="badge badge-muted">Unavailable</span>');
      return `
        <div class="item-card">
          <div class="item-card-top">
            <div class="item-card-title">
              <span>${esc(t.name || t.id)}</span>
            </div>
            ${statusBadge}
          </div>
          <div class="item-card-note">${esc(t.description || '')}</div>
          ${t.message ? `<div class="item-card-path">${esc(t.message)}</div>` : ''}
          <div class="item-card-foot">
            <span class="mono">${esc(t.id || '')}</span>
            ${t.safe ? '<span class="badge badge-ok">Safe</span>' : '<span class="badge badge-warn">Extended</span>'}
          </div>
        </div>`;
    }).join('');
  }

  $('optimizeSafeToggle').addEventListener('change', () => loadOptimizeScan());
  $('optimizeRescanBtn').addEventListener('click', () => loadOptimizeScan());

  async function runOptimize(dryRun) {
    const safeOnly = $('optimizeSafeToggle').checked;
    if (!dryRun) {
      const res = await openConfirmModal({
        title: 'Run System Optimization',
        desc: safeOnly
          ? 'Execute safe system maintenance tasks (font cache, desktop/icon DB refresh, Firefox SQLite vacuum if closed, health check).'
          : 'Execute all available optimization tasks including extended maintenance.',
        showTrash: false,
        confirmLabel: 'Run Optimization',
      });
      if (!res.confirmed) return;
    }
    state.optimize.busy = true;
    try {
      const result = await apiPost('/api/optimize/run', { safe_only: safeOnly, dry_run: dryRun });
      state.optimize.data = result;
      renderOptimize();
      if (dryRun) {
        showBanner('optimizeBanner', 'info', '<strong>Dry-Run Preview:</strong> Listed available optimization tasks without making changes.');
      } else {
        showBanner('optimizeBanner', 'ok', '<strong>Optimization complete:</strong> All eligible maintenance tasks finished.');
        toast('System optimization completed');
      }
    } catch (err) {
      showBanner('optimizeBanner', 'err', `<strong>Optimization failed:</strong> ${esc(err.message)}`);
      toast(err.message, 'err');
    } finally {
      state.optimize.busy = false;
    }
  }

  $('optimizeDryRunBtn').addEventListener('click', () => runOptimize(true));
  $('optimizeRunBtn').addEventListener('click', () => runOptimize(false));

  /* ---------- 7. LIVE STATUS VIEW ---------- */

  function pushSample(arr, val, max = 40) {
    arr.push(Number(val) || 0);
    if (arr.length > max) arr.shift();
  }

  function renderSparkline(svgId, samples, color, maxVal = 100) {
    const svg = $(svgId);
    if (!svg) return;
    const vb = svg.getAttribute('viewBox')?.split(' ').map(Number) || [0, 0, 200, 40];
    const w = vb[2];
    const h = vb[3];
    if (samples.length < 2) {
      svg.innerHTML = `<line x1="0" y1="${h - 2}" x2="${w}" y2="${h - 2}" stroke="${color}" stroke-opacity="0.25" stroke-width="1.5"/>`;
      return;
    }
    const peak = Math.max(maxVal, ...samples, 1);
    const step = w / Math.max(1, samples.length - 1);
    const pts = samples.map((v, i) => {
      const x = i * step;
      const y = h - 3 - ((Math.max(0, v) / peak) * (h - 6));
      return `${x.toFixed(1)},${y.toFixed(1)}`;
    });
    const areaPts = `0,${h} ${pts.join(' ')} ${w},${h}`;
    svg.innerHTML = `
      <polygon points="${areaPts}" fill="${color}" fill-opacity="0.14"/>
      <polyline points="${pts.join(' ')}" fill="none" stroke="${color}" stroke-width="1.8" stroke-linejoin="round" stroke-linecap="round"/>`;
  }

  function updateSidebarHealth(snap) {
    const score = Number(snap?.health_score ?? 100);
    $('sidebarHost').textContent = snap?.hostname || 'Local Host';
    $('sidebarScore').textContent = `Health ${score}/100`;
    const dot = $('sidebarHealthDot');
    dot.className = `dot ${score >= 80 ? 'dot-ok' : score >= 55 ? 'dot-warn' : 'dot-err'}`;
  }

  async function loadStatus() {
    if (state.status.busy) return;
    state.status.busy = true;
    try {
      const snap = await apiGet('/api/status');
      state.status.data = snap;
      updateSidebarHealth(snap);
      renderStatus(snap);
    } catch (err) {
      if (state.activeView === 'status') {
        $('statusHostLine').textContent = `Status error: ${err.message}`;
      }
    } finally {
      state.status.busy = false;
    }
  }

  function renderStatus(s) {
    if (!s) return;
    const cpuPct = Number(s.cpu_total_pct ?? s.cpu?.total_pct ?? 0);
    const memTotal = Number(s.mem_total ?? s.memory?.total_bytes ?? 0);
    const memUsed = Number(s.mem_used ?? s.memory?.used_bytes ?? 0);
    const memPct = memTotal > 0 ? (memUsed / memTotal) * 100 : 0;
    const swapTotal = Number(s.swap_total ?? s.memory?.swap_total ?? 0);
    const swapUsed = Number(s.swap_used ?? s.memory?.swap_used ?? 0);
    const swapPct = swapTotal > 0 ? (swapUsed / swapTotal) * 100 : 0;
    const diskR = Number(s.disk_read_mb_s ?? 0);
    const diskW = Number(s.disk_write_mb_s ?? 0);
    const netRx = Number(s.net_rx_kb_s ?? 0);
    const netTx = Number(s.net_tx_kb_s ?? 0);

    pushSample(state.status.cpuHist, cpuPct);
    pushSample(state.status.memHist, memPct);
    pushSample(state.status.ioHist, diskR + diskW);

    $('statusHostLine').textContent = `${s.hostname || 'localhost'} · ${s.os_name || 'Linux'} · Kernel ${s.kernel || '--'} · Updated ${s.timestamp ? s.timestamp.replace('T', ' ').replace('Z', ' UTC') : 'just now'}`;
    $('statusUptime').textContent = `Up ${formatUptime(s.uptime_sec)}`;

    // Gauge
    const score = Math.max(0, Math.min(100, Number(s.health_score ?? 100)));
    const circ = 2 * Math.PI * 50;
    const gauge = $('healthGaugeCircle');
    gauge.style.strokeDashoffset = (circ * (1 - score / 100)).toFixed(2);
    gauge.style.stroke = score >= 80 ? '#10b981' : score >= 55 ? '#f59e0b' : '#f43f5e';
    $('statusHealthScore').textContent = String(score);

    const alerts = Array.isArray(s.alerts) ? s.alerts : [];
    $('statusAlerts').innerHTML = alerts.length
      ? alerts.map((a) => `<div class="alert-pill">${esc(a)}</div>`).join('')
      : '<div class="alert-ok">All subsystems nominal</div>';

    // CPU
    $('statusCpuPct').textContent = `${cpuPct.toFixed(1)}%`;
    $('statusLoadAvg').textContent = `Load avg: ${(Number(s.load_1) || 0).toFixed(2)}, ${(Number(s.load_5) || 0).toFixed(2)}, ${(Number(s.load_15) || 0).toFixed(2)}`;
    renderSparkline('sparkCpu', state.status.cpuHist, '#38bdf8', 100);
    const cores = Array.isArray(s.cpu_cores_pct) ? s.cpu_cores_pct : [];
    $('statusCoreBars').innerHTML = cores.map((c, idx) => {
      const pct = Math.max(4, Math.min(100, Number(c) || 0));
      return `<div class="core-bar" title="Core ${idx}: ${pct.toFixed(0)}%"><div class="core-bar-fill" style="height:${pct}%"></div></div>`;
    }).join('');

    // Memory & Swap
    $('statusMemPct').textContent = `${memPct.toFixed(1)}%`;
    $('statusMemDetail').textContent = `${formatBytes(memUsed)} / ${formatBytes(memTotal)} (Avail ${formatBytes(s.mem_available || 0)})`;
    $('statusMemBar').style.width = `${Math.min(100, memPct).toFixed(1)}%`;
    $('statusMemBar').className = `progress-fill ${memPct > 88 ? 'rose' : memPct > 72 ? 'amber' : 'emerald'}`;
    $('statusSwapDetail').textContent = swapTotal > 0 ? `Swap: ${formatBytes(swapUsed)} / ${formatBytes(swapTotal)} (${swapPct.toFixed(0)}%)` : 'Swap: disabled';
    $('statusSwapBar').style.width = `${Math.min(100, swapPct).toFixed(1)}%`;
    renderSparkline('sparkMem', state.status.memHist, '#34d399', 100);

    // I/O & Net
    $('statusDiskR').textContent = `${diskR.toFixed(2)} MB/s`;
    $('statusDiskW').textContent = `${diskW.toFixed(2)} MB/s`;
    $('statusNetRx').textContent = `${netRx.toFixed(1)} KB/s`;
    $('statusNetTx').textContent = `${netTx.toFixed(1)} KB/s`;
    renderSparkline('sparkIo', state.status.ioHist, '#a78bfa', 10);

    // Services & Thermals
    const badges = [];
    const dRun = Number(s.docker_running ?? -1);
    const dTot = Number(s.docker_total ?? -1);
    if (dTot >= 0) {
      badges.push(`<span class="badge badge-info">Docker: ${dRun}/${dTot} running</span>`);
    } else {
      badges.push('<span class="badge badge-muted">Docker: N/A</span>');
    }
    const fSys = Number(s.failed_systemd_system ?? 0);
    const fUsr = Number(s.failed_systemd_user ?? 0);
    badges.push(`<span class="badge ${fSys > 0 ? 'badge-err' : 'badge-ok'}">Systemd: ${fSys} failed</span>`);
    badges.push(`<span class="badge ${fUsr > 0 ? 'badge-warn' : 'badge-ok'}">User units: ${fUsr} failed</span>`);
    $('statusServiceBadges').innerHTML = badges.join('');

    const temps = Array.isArray(s.temps) ? s.temps : [];
    $('statusTemps').innerHTML = temps.length
      ? temps.slice(0, 8).map((t) => {
          const c = Number(t.celsius) || 0;
          const cls = c >= 85 ? 'accent-rose' : c >= 70 ? 'accent-amber' : 'accent-emerald';
          return `<span class="temp-pill"><span>${esc(t.label)}</span><strong class="${cls}">${c.toFixed(1)}°C</strong></span>`;
        }).join('')
      : '<span class="metric-sub">No thermal sensors exposed</span>';

    // Filesystems
    const fsList = Array.isArray(s.filesystems) ? s.filesystems : [];
    $('statusFilesystems').innerHTML = fsList.length
      ? fsList.map((fs) => {
          const pct = Math.min(100, Number(fs.used_pct) || 0);
          const cls = pct >= 88 ? 'rose' : pct >= 75 ? 'amber' : 'emerald';
          return `
            <div class="fs-row">
              <div class="fs-row-head">
                <div><span class="fs-mount">${esc(fs.mount)}</span> <span class="badge badge-muted">${esc(fs.fstype || '')}</span> <span class="mono" style="color:var(--text-dim)">${esc(fs.device || '')}</span></div>
                <div class="fs-meta">${formatBytes(fs.used_bytes)} / ${formatBytes(fs.total_bytes)} (<strong>${pct.toFixed(1)}%</strong> · Inodes ${(Number(fs.inode_pct) || 0).toFixed(1)}%)</div>
              </div>
              <div class="progress-bar"><div class="progress-fill ${cls}" style="width:${pct.toFixed(1)}%"></div></div>
            </div>`;
        }).join('')
      : '<div class="empty-state">No mounted filesystems reported.</div>';

    // Top processes
    const topCpu = Array.isArray(s.top_cpu) ? s.top_cpu : [];
    $('statusTopCpu').innerHTML = topCpu.length
      ? topCpu.map((p) => `<tr><td class="mono">${p.pid}</td><td class="mono">${esc(p.name)}</td><td class="num"><strong>${(Number(p.cpu_pct) || 0).toFixed(1)}%</strong></td><td class="num">${formatBytes(p.rss_bytes || 0)}</td></tr>`).join('')
      : '<tr><td colspan="4" class="empty-state">No process data</td></tr>';

    const topMem = Array.isArray(s.top_mem) ? s.top_mem : [];
    $('statusTopMem').innerHTML = topMem.length
      ? topMem.map((p) => `<tr><td class="mono">${p.pid}</td><td class="mono">${esc(p.name)}</td><td class="num"><strong>${formatBytes(p.rss_bytes || 0)}</strong></td><td class="num">${(Number(p.cpu_pct) || 0).toFixed(1)}%</td></tr>`).join('')
      : '<tr><td colspan="4" class="empty-state">No process data</td></tr>';
  }

  function syncStatusTimer() {
    if (state.status.timer) {
      clearInterval(state.status.timer);
      state.status.timer = null;
    }
    if (state.activeView === 'status' && $('statusAutoRefresh').checked) {
      state.status.timer = setInterval(() => loadStatus(), 3000);
    }
  }

  $('statusAutoRefresh').addEventListener('change', syncStatusTimer);
  $('statusRefreshBtn').addEventListener('click', () => loadStatus());

  /* ---------- 8. HISTORY, SCHEDULE & DOCTOR VIEW ---------- */

  async function loadHistoryAndSchedule() {
    await Promise.all([loadSchedule(), loadDoctor(), loadHistory()]);
  }

  async function loadSchedule() {
    $('scheduleBody').innerHTML = '<div class="empty-state"><span class="spinner"></span> Checking schedule...</div>';
    try {
      const s = await apiGet('/api/schedule');
      state.history.schedule = s;
      $('scheduleBody').innerHTML = `
        <div class="kv-row"><span class="kv-key">Systemd Timer Unit</span>${s.unit_installed ? '<span class="badge badge-ok">Installed</span>' : '<span class="badge badge-warn">Not Installed</span>'}</div>
        <div class="kv-row"><span class="kv-key">Timer Enabled</span>${s.timer_enabled ? '<span class="badge badge-ok">Enabled</span>' : '<span class="badge badge-muted">Disabled</span>'}</div>
        <div class="kv-row"><span class="kv-key">Timer Active</span>${s.timer_active ? '<span class="badge badge-ok">Active</span>' : '<span class="badge badge-muted">Inactive</span>'}</div>
        <div class="kv-row"><span class="kv-key">Next Run</span><span class="mono">${esc(s.next_run || 'Not scheduled')}</span></div>
        <div class="kv-row"><span class="kv-key">Last Run</span><span class="mono">${esc(s.last_run || 'Never')}</span></div>
        ${s.sidecar_exists ? `<div class="kv-row"><span class="kv-key">Antigravity Sidecar</span><span class="badge badge-info">Configured</span></div>${s.sidecar_path ? `<div class="item-card-path">${esc(s.sidecar_path)}</div>` : ''}` : ''}
      `;
    } catch (err) {
      $('scheduleBody').innerHTML = `<div class="empty-state">Failed to read schedule: ${esc(err.message)}</div>`;
    }
  }

  async function loadDoctor() {
    $('doctorList').innerHTML = '<div class="empty-state"><span class="spinner"></span> Running diagnostics...</div>';
    try {
      const data = await apiGet('/api/doctor');
      const checks = Array.isArray(data) ? data : (Array.isArray(data?.checks) ? data.checks : (Array.isArray(data?.items) ? data.items : []));
      state.history.doctor = checks;
      $('doctorList').innerHTML = checks.length
        ? checks.map((c) => {
            const st = String(c.status || 'ok').toLowerCase();
            const cls = st === 'ok' ? 'badge-ok' : st === 'warn' ? 'badge-warn' : 'badge-err';
            return `
              <div class="doctor-row">
                <div class="doctor-main">
                  <div class="doctor-name">${esc(c.name || c.id)}</div>
                  <div class="doctor-detail">${esc(c.detail || '')}</div>
                  ${c.fix_hint ? `<div class="doctor-fix">Hint: ${esc(c.fix_hint)}</div>` : ''}
                </div>
                <span class="badge ${cls}">${esc(st.toUpperCase())}</span>
              </div>`;
          }).join('')
        : '<div class="empty-state">No diagnostics reported.</div>';
    } catch (err) {
      $('doctorList').innerHTML = `<div class="empty-state">Doctor check failed: ${esc(err.message)}</div>`;
    }
  }

  async function loadHistory() {
    $('historyTableBody').innerHTML = '<tr><td colspan="7" class="empty-state"><span class="spinner"></span> Loading history...</td></tr>';
    try {
      const data = await apiGet('/api/history');
      const entries = Array.isArray(data) ? data : (Array.isArray(data?.entries) ? data.entries : (Array.isArray(data?.history) ? data.history : []));
      state.history.entries = entries;
      const tbody = $('historyTableBody');
      if (!entries.length) {
        tbody.innerHTML = '<tr><td colspan="7" class="empty-state">No cleanup runs recorded yet.</td></tr>';
        return;
      }
      tbody.innerHTML = entries.map((e) => {
        const mode = e.dry_run
          ? '<span class="badge badge-info">Dry-Run</span>'
          : (e.used_trash ? '<span class="badge badge-warn">Trash</span>' : '<span class="badge badge-ok">Cleaned</span>');
        return `
          <tr>
            <td class="mono">${esc((e.timestamp || '').replace('T', ' ').replace('Z', ''))}</td>
            <td class="mono"><strong>${esc(e.command || '')}</strong>${e.profile ? ` <span class="badge badge-muted">${esc(e.profile)}</span>` : ''}</td>
            <td>${mode}</td>
            <td class="num"><strong class="accent-emerald">${formatBytes(e.freed_bytes || 0)}</strong></td>
            <td class="num">${formatNum(e.items_cleaned || 0)}${e.items_skipped ? ` <span style="color:var(--text-dim)">(${e.items_skipped} skip)</span>` : ''}</td>
            <td class="num">${formatDuration(e.duration_ms || 0)}</td>
            <td>${esc(e.summary || '')}</td>
          </tr>`;
      }).join('');
    } catch (err) {
      $('historyTableBody').innerHTML = `<tr><td colspan="7" class="empty-state">History load failed: ${esc(err.message)}</td></tr>`;
    }
  }

  $('scheduleRefreshBtn').addEventListener('click', loadSchedule);
  $('doctorRefreshBtn').addEventListener('click', loadDoctor);
  $('historyRefreshBtn').addEventListener('click', loadHistory);

  /* ---------- Bootstrap ---------- */

  // Fetch lightweight initial health pill for sidebar, and load default view (clean)
  apiGet('/api/status').then((snap) => updateSidebarHealth(snap)).catch(() => {});
  state.loadedViews.add('clean');
  loadCleanScan();
})();
