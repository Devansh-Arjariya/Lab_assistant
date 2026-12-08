const $ = (id) => document.getElementById(id);

const state = {
  view: 'dashboard',
  activeSession: null,
  pollTimer: null,
  dashboard: null,
  records: { students: [], equipment: [] },
  transactions: [],
  filters: {
    equipment: 'all',
    students: 'all',
    audit: 'all'
  },
  search: {
    equipment: '',
    students: '',
    audit: ''
  }
};

const VIEW_META = {
  dashboard: {
    title: 'Laboratory Overview',
    subtitle: 'Real-time asset availability, active RFID custody, and transaction telemetry'
  },
  terminal: {
    title: 'RFID Transaction Terminal',
    subtitle: 'Interactive dual-scan hardware workflow for equipment checkout and return'
  },
  equipment: {
    title: 'Equipment Inventory',
    subtitle: 'Manage laboratory assets, RFID hardware tags, and live availability'
  },
  students: {
    title: 'Student Directory',
    subtitle: 'Authorized student researchers, RFID badges, and active custody counts'
  },
  audit: {
    title: 'Custody Audit Log',
    subtitle: 'Complete historical record of equipment issues, returns, and loan durations'
  }
};

function esc(value) {
  return String(value ?? '').replace(/[&<>"']/g, (ch) => ({
    '&': '&amp;',
    '<': '&lt;',
    '>': '&gt;',
    '"': '&quot;',
    "'": '&#39;'
  }[ch]));
}

async function api(url, opts = {}) {
  const res = await fetch(url, {
    headers: { 'Content-Type': 'application/json' },
    ...opts
  });
  if (res.redirected && res.url.includes('/login')) {
    window.location.href = '/login';
    throw new Error('Session expired. Redirecting to login...');
  }
  const data = await res.json();
  if (!res.ok) throw new Error(data.error || 'Request failed');
  return data;
}

let toastTimer = null;
function toast(message, kind = 'info') {
  const el = $('toast');
  el.textContent = message;
  el.className = `toast show ${kind}`;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => {
    el.className = 'toast';
  }, 3200);
}

function formatDateTime(iso) {
  if (!iso) return '—';
  const d = new Date(iso);
  if (Number.isNaN(d.getTime())) return iso;
  return d.toLocaleString(undefined, {
    month: 'short',
    day: '2-digit',
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit'
  });
}

function formatDuration(startIso, endIso) {
  if (!startIso) return '—';
  const start = new Date(startIso).getTime();
  const end = endIso ? new Date(endIso).getTime() : Date.now();
  if (Number.isNaN(start) || Number.isNaN(end) || end < start) return '—';
  const totalSec = Math.floor((end - start) / 1000);
  if (totalSec < 60) return `${totalSec}s`;
  const mins = Math.floor(totalSec / 60);
  if (mins < 60) return `${mins}m`;
  const hrs = Math.floor(mins / 60);
  const remMins = mins % 60;
  if (hrs < 24) return `${hrs}h ${remMins}m`;
  const days = Math.floor(hrs / 24);
  return `${days}d ${hrs % 24}h`;
}

function copyUid(uid) {
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(uid).then(() => toast(`Copied UID ${uid}`, 'success'));
  } else {
    toast(`UID: ${uid}`);
  }
}

/* =========================================================
   Navigation & Sidebar
   ========================================================= */
function switchView(viewName) {
  if (!VIEW_META[viewName]) return;
  state.view = viewName;

  document.querySelectorAll('.nav-item').forEach((btn) => {
    btn.classList.toggle('active', btn.dataset.view === viewName);
  });
  document.querySelectorAll('.view').forEach((sec) => {
    sec.classList.toggle('active', sec.id === `view-${viewName}`);
  });

  $('viewTitle').textContent = VIEW_META[viewName].title;
  $('viewSubtitle').textContent = VIEW_META[viewName].subtitle;

  closeMobileSidebar();

  if (viewName === 'audit') {
    loadTransactions();
  }
}

function openMobileSidebar() {
  $('sidebar').classList.add('open');
  $('sidebarBackdrop').classList.add('open');
}

function closeMobileSidebar() {
  $('sidebar').classList.remove('open');
  $('sidebarBackdrop').classList.remove('open');
}

document.querySelectorAll('.nav-item').forEach((btn) => {
  btn.addEventListener('click', () => switchView(btn.dataset.view));
});
$('menuToggle')?.addEventListener('click', openMobileSidebar);
$('sidebarClose')?.addEventListener('click', closeMobileSidebar);
$('sidebarBackdrop')?.addEventListener('click', closeMobileSidebar);

/* =========================================================
   Live Clock
   ========================================================= */
function updateClock() {
  const now = new Date();
  $('liveClock').textContent = now.toLocaleTimeString([], {
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit'
  });
}
updateClock();
setInterval(updateClock, 1000);

/* =========================================================
   Data Refresh & Rendering
   ========================================================= */
async function refresh() {
  try {
    const [dash, recs] = await Promise.all([
      api('/api/dashboard'),
      api('/api/records')
    ]);
    state.dashboard = dash;
    state.records = recs;

    renderDashboard(dash);
    renderEquipmentTable();
    renderStudentsTable();

    $('navEquipCount').textContent = recs.equipment.length;
    $('navStudentCount').textContent = recs.students.length;

    if (dash.device_id) {
      $('deviceIdLabel').textContent = dash.device_id;
    }
    $('syncDot').className = 'status-dot online';
    $('lastSyncTime').textContent = `Synced ${new Date().toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' })}`;

    // Recover active session if browser refreshed mid-scan
    if (!state.activeSession && dash.active_session) {
      state.activeSession = dash.active_session.session_id;
      renderSessionState(dash.active_session);
      schedulePoll();
    }

    if (state.view === 'audit') {
      loadTransactions();
    }
  } catch (err) {
    $('syncDot').className = 'status-dot offline';
    $('lastSyncTime').textContent = 'Connection interrupted';
    toast(err.message, 'error');
  }
}

function renderDashboard(d) {
  $('total').textContent = d.total;
  $('available').textContent = d.available;
  $('occupiedCount').textContent = d.occupied;
  $('studentsCount').textContent = d.students;

  const pct = d.total > 0 ? Math.round((d.occupied / d.total) * 100) : 0;
  $('utilizationBar').style.width = `${pct}%`;
  $('utilizationText').textContent = `${pct}% in use`;

  // Occupied tables (Dashboard & Terminal)
  const occupiedHtml = d.occupied_items.map((x) => `
    <tr>
      <td>
        <span class="code-tag mono">${esc(x.equipment_code)}</span>
        <strong>${esc(x.name)}</strong>
      </td>
      <td>
        <span class="uid-chip mono">${esc(x.rfid_uid)}</span>
      </td>
      <td>${esc(x.student_code)} — ${esc(x.student_name)}</td>
      <td class="mono">${formatDuration(x.issue_time)}</td>
      <td class="text-right">
        <button class="btn btn-outline btn-xs" onclick="adminReturnEquipment(${x.id})">Mark Returned</button>
      </td>
    </tr>
  `).join('') || '<tr><td colspan="5" class="empty-cell">All active laboratory equipment is currently available.</td></tr>';
  $('occupiedTable').innerHTML = occupiedHtml;

  const termOccupiedHtml = d.occupied_items.map((x) => `
    <tr>
      <td><span class="code-tag mono">${esc(x.equipment_code)}</span> ${esc(x.name)}</td>
      <td>${esc(x.student_code)} — ${esc(x.student_name)}</td>
      <td class="mono">${formatDateTime(x.issue_time)}</td>
    </tr>
  `).join('') || '<tr><td colspan="3" class="empty-cell">No equipment currently on loan.</td></tr>';
  $('termOccupiedTable').innerHTML = termOccupiedHtml;

  // Recent history
  $('historyTable').innerHTML = d.recent.map((x) => `
    <tr>
      <td><span class="code-tag mono">${esc(x.equipment_code)}</span> ${esc(x.equipment_name)}</td>
      <td>${esc(x.student_code)} — ${esc(x.student_name)}</td>
      <td class="mono">${formatDateTime(x.issue_time)}</td>
      <td class="mono">${formatDateTime(x.return_time)}</td>
      <td class="mono">${formatDuration(x.issue_time, x.return_time)}</td>
      <td>${renderTxBadge(x.status)}</td>
    </tr>
  `).join('') || '<tr><td colspan="6" class="empty-cell">No custody transactions recorded yet.</td></tr>';
}

function renderTxBadge(status) {
  if (status === 'ISSUED') {
    return '<span class="badge badge-warning">ISSUED</span>';
  }
  return '<span class="badge badge-success">RETURNED</span>';
}

function renderEquipmentTable() {
  const q = state.search.equipment.trim().toLowerCase();
  const f = state.filters.equipment;

  const rows = state.records.equipment.filter((x) => {
    const isOccupied = Boolean(x.borrower_code);
    if (f === 'available' && (!x.active || isOccupied)) return false;
    if (f === 'occupied' && (!x.active || !isOccupied)) return false;
    if (f === 'inactive' && x.active) return false;
    if (q) {
      const hay = `${x.equipment_code} ${x.name} ${x.rfid_uid} ${x.borrower_name || ''}`.toLowerCase();
      if (!hay.includes(q)) return false;
    }
    return true;
  });

  $('equipmentTable').innerHTML = rows.map((x) => {
    const custodyBadge = !x.active
      ? '<span class="badge badge-neutral">Disabled</span>'
      : x.borrower_code
        ? `<span class="badge badge-warning">Issued to ${esc(x.borrower_code)}</span>`
        : '<span class="badge badge-success">Available</span>';

    const stateBadge = x.active
      ? '<span class="badge badge-info">Active</span>'
      : '<span class="badge badge-neutral">Inactive</span>';

    return `
      <tr>
        <td><span class="code-tag mono">${esc(x.equipment_code)}</span></td>
        <td>
          <div class="entity-cell">
            <span class="entity-icon lab" aria-hidden="true">
              <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M9 3h6"/><path d="M10 3v6.5L5.2 17.6A2 2 0 0 0 6.9 20.5h10.2a2 2 0 0 0 1.7-2.9L14 9.5V3"/></svg>
            </span>
            <strong>${esc(x.name)}</strong>
          </div>
        </td>
        <td>
          <span class="uid-chip mono">
            ${esc(x.rfid_uid)}
            <button type="button" class="copy-btn" onclick="copyUid('${esc(x.rfid_uid)}')" title="Copy UID" aria-label="Copy UID">
              <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect width="14" height="14" x="8" y="8" rx="2"/><path d="M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2"/></svg>
            </button>
          </span>
        </td>
        <td>${custodyBadge}</td>
        <td>${stateBadge}</td>
        <td class="text-right">
          <div class="row-actions">
            ${x.borrower_code ? `<button class="btn btn-success-ghost btn-xs" onclick="adminReturnEquipment(${x.id})">Return</button>` : ''}
            <button class="btn btn-outline btn-xs" onclick="openRecordModal('equipment', ${x.id})">Edit</button>
            <button class="btn ${x.active ? 'btn-danger-ghost' : 'btn-success-ghost'} btn-xs" onclick="toggleRecord('equipment', ${x.id})">
              ${x.active ? 'Deactivate' : 'Reactivate'}
            </button>
          </div>
        </td>
      </tr>
    `;
  }).join('') || '<tr><td colspan="6" class="empty-cell">No equipment records match the current filter.</td></tr>';
}

function renderStudentsTable() {
  const q = state.search.students.trim().toLowerCase();
  const f = state.filters.students;

  const rows = state.records.students.filter((x) => {
    if (f === 'active' && !x.active) return false;
    if (f === 'inactive' && x.active) return false;
    if (f === 'loans' && (!x.open_loans || x.open_loans < 1)) return false;
    if (q) {
      const hay = `${x.student_code} ${x.name} ${x.rfid_uid}`.toLowerCase();
      if (!hay.includes(q)) return false;
    }
    return true;
  });

  $('studentsTable').innerHTML = rows.map((x) => {
    const loansBadge = x.open_loans > 0
      ? `<span class="badge badge-warning">${x.open_loans} active</span>`
      : '<span class="badge badge-neutral">0</span>';

    const stateBadge = x.active
      ? '<span class="badge badge-info">Active</span>'
      : '<span class="badge badge-neutral">Inactive</span>';

    return `
      <tr>
        <td><span class="code-tag mono">${esc(x.student_code)}</span></td>
        <td>
          <div class="entity-cell">
            <span class="entity-icon user" aria-hidden="true">
              <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M20 21v-2a4 4 0 0 0-4-4H8a4 4 0 0 0-4 4v2"/><circle cx="12" cy="7" r="4"/></svg>
            </span>
            <strong>${esc(x.name)}</strong>
          </div>
        </td>
        <td>
          <span class="uid-chip mono">
            ${esc(x.rfid_uid)}
            <button type="button" class="copy-btn" onclick="copyUid('${esc(x.rfid_uid)}')" title="Copy UID" aria-label="Copy UID">
              <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect width="14" height="14" x="8" y="8" rx="2"/><path d="M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2"/></svg>
            </button>
          </span>
        </td>
        <td>${loansBadge}</td>
        <td>${stateBadge}</td>
        <td class="text-right">
          <div class="row-actions">
            <button class="btn btn-outline btn-xs" onclick="openRecordModal('students', ${x.id})">Edit</button>
            <button class="btn ${x.active ? 'btn-danger-ghost' : 'btn-success-ghost'} btn-xs" onclick="toggleRecord('students', ${x.id})">
              ${x.active ? 'Deactivate' : 'Reactivate'}
            </button>
          </div>
        </td>
      </tr>
    `;
  }).join('') || '<tr><td colspan="6" class="empty-cell">No student records match the current filter.</td></tr>';
}

/* =========================================================
   Audit Log & CSV Export
   ========================================================= */
async function loadTransactions() {
  try {
    const data = await api('/api/transactions');
    state.transactions = data.transactions || [];
    renderAuditTable();
  } catch (err) {
    toast(err.message, 'error');
  }
}

function getFilteredTransactions() {
  const q = state.search.audit.trim().toLowerCase();
  const f = state.filters.audit;
  return state.transactions.filter((x) => {
    if (f !== 'all' && x.status !== f) return false;
    if (q) {
      const hay = `${x.id} ${x.equipment_code} ${x.equipment_name} ${x.student_code} ${x.student_name}`.toLowerCase();
      if (!hay.includes(q)) return false;
    }
    return true;
  });
}

function renderAuditTable() {
  const rows = getFilteredTransactions();
  $('auditTable').innerHTML = rows.map((x) => `
    <tr>
      <td class="mono">#${x.id}</td>
      <td><span class="code-tag mono">${esc(x.equipment_code)}</span> ${esc(x.equipment_name)}</td>
      <td>${esc(x.student_code)} — ${esc(x.student_name)}</td>
      <td class="mono">${formatDateTime(x.issue_time)}</td>
      <td class="mono">${formatDateTime(x.return_time)}</td>
      <td class="mono">${formatDuration(x.issue_time, x.return_time)}</td>
      <td>${renderTxBadge(x.status)}</td>
    </tr>
  `).join('') || '<tr><td colspan="7" class="empty-cell">No audit events match your criteria.</td></tr>';
}

function exportAuditCsv() {
  const rows = getFilteredTransactions();
  if (!rows.length) {
    toast('No transactions to export', 'error');
    return;
  }
  const header = ['Transaction ID', 'Equipment Code', 'Equipment Name', 'Student Code', 'Student Name', 'Issue Time', 'Return Time', 'Status'];
  const csvLines = [
    header.join(','),
    ...rows.map((r) => [
      r.id,
      `"${String(r.equipment_code).replace(/"/g, '""')}"`,
      `"${String(r.equipment_name).replace(/"/g, '""')}"`,
      `"${String(r.student_code).replace(/"/g, '""')}"`,
      `"${String(r.student_name).replace(/"/g, '""')}"`,
      `"${r.issue_time || ''}"`,
      `"${r.return_time || ''}"`,
      r.status
    ].join(','))
  ];
  const blob = new Blob([csvLines.join('\n')], { type: 'text/csv;charset=utf-8;' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = `lab_custody_audit_${new Date().toISOString().slice(0, 10)}.csv`;
  a.click();
  URL.revokeObjectURL(url);
  toast('Audit CSV exported', 'success');
}

/* =========================================================
   Search & Filter Wiring
   ========================================================= */
$('equipmentSearch')?.addEventListener('input', (e) => {
  state.search.equipment = e.target.value;
  renderEquipmentTable();
});
$('studentsSearch')?.addEventListener('input', (e) => {
  state.search.students = e.target.value;
  renderStudentsTable();
});
$('auditSearch')?.addEventListener('input', (e) => {
  state.search.audit = e.target.value;
  renderAuditTable();
});

function wireFilterGroup(containerId, key, renderFn) {
  const container = $(containerId);
  if (!container) return;
  container.querySelectorAll('.filter-pill').forEach((pill) => {
    pill.addEventListener('click', () => {
      container.querySelectorAll('.filter-pill').forEach((p) => p.classList.remove('active'));
      pill.classList.add('active');
      state.filters[key] = pill.dataset.filter;
      renderFn();
    });
  });
}

wireFilterGroup('equipmentFilters', 'equipment', renderEquipmentTable);
wireFilterGroup('studentFilters', 'students', renderStudentsTable);
wireFilterGroup('auditFilters', 'audit', renderAuditTable);

/* =========================================================
   Record Add / Edit Modal
   ========================================================= */
function openRecordModal(kind, recordId = null) {
  const isStudent = kind === 'students';
  $('modalKind').value = kind;
  $('modalRecordId').value = recordId ? String(recordId) : '';

  $('modalCodeLabel').textContent = isStudent ? 'Student Code' : 'Equipment Code';
  $('modalCode').placeholder = isStudent ? 'e.g. S3' : 'e.g. E3';
  $('modalNameLabel').textContent = isStudent ? 'Student Full Name' : 'Equipment Name';
  $('modalName').placeholder = isStudent ? 'e.g. Priya Sharma' : 'e.g. Digital Oscilloscope';

  if (recordId) {
    const list = isStudent ? state.records.students : state.records.equipment;
    const item = list.find((r) => r.id === recordId);
    if (!item) return;
    $('modalTitle').textContent = isStudent ? 'Edit Student Record' : 'Edit Equipment Asset';
    $('modalSubtitle').textContent = 'Update identifier, display name, or linked RFID UID';
    $('modalCode').value = isStudent ? item.student_code : item.equipment_code;
    $('modalName').value = item.name;
    $('modalUid').value = item.rfid_uid;
    $('modalSubmitBtn').textContent = 'Save Changes';
  } else {
    $('modalTitle').textContent = isStudent ? 'Register New Student' : 'Register New Equipment';
    $('modalSubtitle').textContent = isStudent
      ? 'Assign an RFID access badge to an authorized student'
      : 'Bind an RFID asset tag to a laboratory instrument';
    $('modalCode').value = '';
    $('modalName').value = '';
    $('modalUid').value = '';
    $('modalSubmitBtn').textContent = isStudent ? 'Register Student' : 'Register Equipment';
  }

  $('recordModalBackdrop').classList.remove('hidden');
  setTimeout(() => $('modalCode').focus(), 40);
}

function closeRecordModal() {
  $('recordModalBackdrop').classList.add('hidden');
}

$('recordModalBackdrop')?.addEventListener('click', (e) => {
  if (e.target === $('recordModalBackdrop')) closeRecordModal();
});

document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape' && !$('recordModalBackdrop').classList.contains('hidden')) {
    closeRecordModal();
  }
});

$('recordForm')?.addEventListener('submit', async (e) => {
  e.preventDefault();
  const kind = $('modalKind').value;
  const recordId = $('modalRecordId').value;
  const payload = {
    code: $('modalCode').value.trim(),
    name: $('modalName').value.trim(),
    uid: $('modalUid').value.trim()
  };

  try {
    if (recordId) {
      await api(`/api/records/${kind}/${recordId}`, {
        method: 'PUT',
        body: JSON.stringify(payload)
      });
      toast('Record updated successfully', 'success');
    } else {
      await api(`/api/records/${kind}`, {
        method: 'POST',
        body: JSON.stringify(payload)
      });
      toast('New record registered', 'success');
    }
    closeRecordModal();
    refresh();
  } catch (err) {
    toast(err.message, 'error');
  }
});

async function toggleRecord(kind, id) {
  try {
    await api(`/api/records/${kind}/${id}/toggle`, {
      method: 'POST',
      body: '{}'
    });
    toast('Record status updated', 'success');
    refresh();
  } catch (err) {
    toast(err.message, 'error');
  }
}

async function adminReturnEquipment(equipmentId) {
  const item = state.records.equipment.find((e) => e.id === equipmentId)
    || state.dashboard?.occupied_items?.find((e) => e.id === equipmentId);
  const label = item ? `${item.equipment_code} (${item.name})` : `#${equipmentId}`;
  if (!confirm(`Mark ${label} as returned by administrator?`)) return;
  try {
    await api(`/api/equipment/${equipmentId}/return`, {
      method: 'POST',
      body: '{}'
    });
    toast(`${label} marked as returned`, 'success');
    refresh();
  } catch (err) {
    toast(err.message, 'error');
  }
}

/* =========================================================
   RFID Scan Session & Stepper
   ========================================================= */
async function startScan(operation) {
  try {
    const d = await api('/api/scan/start', {
      method: 'POST',
      body: JSON.stringify({ operation })
    });
    state.activeSession = d.session_id;
    renderSessionState({
      session_id: d.session_id,
      operation: d.operation,
      state: d.state,
      result_message: ''
    });
    toast(`${operation} session initiated`, 'info');
    pollStatus();
  } catch (err) {
    toast(err.message, 'error');
  }
}

async function cancelScan() {
  if (!state.activeSession) {
    toast('No active scan session');
    return;
  }
  try {
    await api('/api/scan/cancel', {
      method: 'POST',
      body: JSON.stringify({ session_id: state.activeSession })
    });
    const prevId = state.activeSession;
    state.activeSession = null;
    clearTimeout(state.pollTimer);
    renderSessionState({
      session_id: prevId,
      operation: '',
      state: 'CANCELLED',
      result_message: 'Session cancelled by administrator.'
    });
    toast('Scan session cancelled', 'info');
  } catch (err) {
    toast(err.message, 'error');
  }
}

function schedulePoll() {
  clearTimeout(state.pollTimer);
  if (state.activeSession) {
    state.pollTimer = setTimeout(pollStatus, 1100);
  }
}

async function pollStatus() {
  if (!state.activeSession) return;
  try {
    const d = await api(`/api/scan/status?session_id=${encodeURIComponent(state.activeSession)}`);
    renderSessionState(d);
    if (['SUCCESS', 'REJECTED', 'CANCELLED'].includes(d.state)) {
      state.activeSession = null;
      refresh();
      return;
    }
  } catch (err) {
    // Keep polling transiently unless session missing
  }
  schedulePoll();
}

function renderSessionState(sess) {
  const s = sess.state || 'IDLE';
  const op = sess.operation || '';
  const isWaiting = s === 'WAIT_STUDENT' || s === 'WAIT_EQUIPMENT';
  const deviceId = $('deviceIdLabel').textContent || 'LAB_DEVICE_01';

  $('btnCancelDash').disabled = !isWaiting;
  $('btnCancelTerm').disabled = !isWaiting;
  $('navLiveBadge').classList.toggle('hidden', !isWaiting);

  // Badges
  const pillClass = isWaiting ? 'active' : s === 'SUCCESS' ? 'success' : (s === 'REJECTED' || s === 'CANCELLED') ? 'error' : 'idle';
  const pillLabel = isWaiting ? `${op} • LIVE` : s;
  ['dashSessionBadge', 'termSessionBadge'].forEach((id) => {
    const el = $(id);
    if (el) {
      el.className = `status-pill ${pillClass}`;
      el.textContent = pillLabel;
    }
  });

  // Readout boxes
  const boxClass = isWaiting ? 'scanning' : s === 'SUCCESS' ? 'success' : (s === 'REJECTED' || s === 'CANCELLED') ? 'error' : '';
  $('scanStatusBox').className = `terminal-readout ${boxClass}`;
  $('termStatusBox').className = `terminal-readout large ${boxClass}`;

  let headline = 'No active scan session. Ready for RFID operation.';
  if (s === 'WAIT_STUDENT') {
    headline = `${op} active — Tap student RFID badge on the reader now.`;
  } else if (s === 'WAIT_EQUIPMENT') {
    const who = sess.student_name ? `${sess.student_code} (${sess.student_name})` : 'Student verified';
    headline = sess.result_message
      ? `${who} • ${sess.result_message} — Scan another equipment tag.`
      : `${who} verified — Tap equipment RFID tag now.`;
  } else if (s === 'SUCCESS') {
    headline = `${op} completed: ${sess.result_message || 'Transaction recorded.'}`;
  } else if (s === 'REJECTED') {
    headline = `${op} rejected: ${sess.result_message || 'Verification failed.'}`;
  } else if (s === 'CANCELLED') {
    headline = sess.result_message || 'Session cancelled.';
  }

  $('scanMessage').textContent = headline;
  $('termScanMessage').textContent = headline;

  const meta = sess.session_id
    ? `Session: ${sess.session_id} • Controller: ${deviceId}`
    : `Controller: ${deviceId}`;
  $('scanMeta').textContent = meta;
  $('termScanMeta').textContent = meta;

  // Stepper states
  const s1 = $('step1');
  const s2 = $('step2');
  const s3 = $('step3');
  [s1, s2, s3].forEach((el) => el.classList.remove('active', 'done'));

  if (s === 'WAIT_STUDENT') {
    s1.classList.add('done');
    $('step1Label').textContent = `${op} mode`;
    s2.classList.add('active');
    $('step2Label').textContent = 'Waiting for badge...';
    $('step3Label').textContent = 'Pending';
  } else if (s === 'WAIT_EQUIPMENT') {
    s1.classList.add('done');
    $('step1Label').textContent = `${op} mode`;
    s2.classList.add('done');
    $('step2Label').textContent = sess.student_name ? `${sess.student_code} — ${sess.student_name}` : 'Verified';
    s3.classList.add('active');
    $('step3Label').textContent = 'Waiting for tag...';
  } else if (s === 'SUCCESS') {
    s1.classList.add('done');
    s2.classList.add('done');
    s3.classList.add('done');
    $('step1Label').textContent = `${op} mode`;
    $('step2Label').textContent = sess.student_name ? `${sess.student_code} — ${sess.student_name}` : 'Verified';
    $('step3Label').textContent = sess.result_message || 'Completed';
  } else {
    $('step1Label').textContent = 'Select Issue / Return';
    $('step2Label').textContent = 'Awaiting card';
    $('step3Label').textContent = 'Awaiting tag';
  }
}

refresh();
setInterval(refresh, 5000);
