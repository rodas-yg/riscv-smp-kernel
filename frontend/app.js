/*
 * PANOPTICON-RV64 // Dystopian Silicon Overseer Frontend Engine
 *
 * Bridges live bare-metal RV64GC SMP telemetry over Server-Sent Events
 * (/api/events, POST /api/cmd, POST /api/reboot) with an automatic 5 Hz
 * hardware-accurate Silicon Twin Simulator fallback when offline or stopped.
 */
(() => {
  'use strict';

  /* =========================================================================
   * Constants & Hardware Metadata
   * ========================================================================= */
  const DIRECTIVE_ORDER = ['steal', 'lockwar', 'rcu', 'tlb', 'cow', 'matmul', 'buddy', 'disk'];

  const BUDDY_LABELS = [
    '4 KiB',
    '8 KiB',
    '16 KiB',
    '32 KiB',
    '64 KiB',
    '128 KiB',
    '256 KiB',
    '512 KiB',
    '1 MiB',
    '2 MiB',
    '4 MiB',
  ];

  const MAG_CLASS_LABELS = ['16B', '32B', '64B', '128B', '256B', '512B', '1024B', '2048B'];

  const SWTCH_COMMENTARY = [
    'Step 1 // push_off() clears SSTATUS.SIE (cpu->noff = 1) and acquires t->lock via atomic ticket amoadd.w. Holding t->lock across swtch() blocks any remote thief hart from touching t mid-flight.',
    'Step 2 // Marks t->state = RUNNABLE while sp STILL points inside t->kstack (16 KiB). Critically, t is NOT pushed to rqs[A] yet — otherwise idle Hart B could steal t and clobber its active stack frame!',
    'Step 3 // swtch(&t->ctx, &cpu->sched_ctx) in swtch.S spills callee-saved ra, sp, s0..s11 (112 B) into t->ctx and pivots sp onto Hart A\'s private scheduler stack while keeping tp = hartid.',
    'Step 4 // Now executing safely off t->kstack on cpu->sched_ctx: scheduler() pushes t into rqs[A].tail (exposing it to peer work-stealing) and finally executes spin_unlock(&t->lock).',
  ];

  const COLORS = {
    bg: '#060a10',
    gridMajor: 'rgba(0, 240, 255, 0.075)',
    gridMinor: 'rgba(148, 163, 184, 0.035)',
    cyan: '#00f0ff',
    cyanDim: 'rgba(0, 240, 255, 0.22)',
    crimson: '#ff2a6d',
    crimsonDim: 'rgba(255, 42, 109, 0.25)',
    amber: '#ffb020',
    amberDim: 'rgba(255, 176, 32, 0.24)',
    emerald: '#10b981',
    emeraldDim: 'rgba(16, 185, 129, 0.24)',
    slate: '#64748b',
    slateDark: '#1e293b',
    textBright: '#e2e8f0',
    textDim: '#94a3b8',
  };

  /* =========================================================================
   * DOM Cache
   * ========================================================================= */
  const $ = (id) => document.getElementById(id);

  const dom = {
    linkStatusPill: $('linkStatusPill'),
    linkPulseDot: $('linkPulseDot'),
    linkStatusText: $('linkStatusText'),
    threatPill: $('threatPill'),
    threatLevelText: $('threatLevelText'),
    topTicks: $('topTicks'),
    topSatp: $('topSatp'),

    btnSmp4: $('btnSmp4'),
    btnSmp8: $('btnSmp8'),
    btnAutopilot: $('btnAutopilot'),
    btnAudio: $('btnAudio'),
    btnCrt: $('btnCrt'),
    btnReboot: $('btnReboot'),

    directiveList: $('directiveList'),

    kpiSw: $('kpiSw'),
    kpiSteals: $('kpiSteals'),
    kpiTlb: $('kpiTlb'),
    kpiCow: $('kpiCow'),
    kpiRcu: $('kpiRcu'),

    siliconCanvas: $('siliconCanvas'),
    hartInspector: $('hartInspector'),
    hiTitle: $('hiTitle'),
    hiTask: $('hiTask'),
    hiPriv: $('hiPriv'),
    hiTicks: $('hiTicks'),
    hiSwSteal: $('hiSwSteal'),
    hiRcu: $('hiRcu'),
    hiDequeSlots: $('hiDequeSlots'),

    xrayTabs: $('xrayTabs'),

    // Tab 01: Sched
    liveDequesGrid: $('liveDequesGrid'),
    btnStepSwtch: $('btnStepSwtch'),
    swtchPipeline: $('swtchPipeline'),
    swtchExplain: $('swtchExplain'),
    btnRefreshTasks: $('btnRefreshTasks'),
    tasksTableBody: $('tasksTableBody'),

    // Tab 02: VM / Sv39 / CoW
    vaInput: $('vaInput'),
    sv39Breakdown: $('sv39Breakdown'),
    vmShootdownReadout: $('vmShootdownReadout'),
    btnStepCow: $('btnStepCow'),
    cowStages: $('cowStages'),
    vmCowTotal: $('vmCowTotal'),

    // Tab 03: Sync / Locks / RCU
    barTicket: $('barTicket'),
    lblTicketCyc: $('lblTicketCyc'),
    barMcs: $('barMcs'),
    lblMcsCyc: $('lblMcsCyc'),
    rcuGpDone: $('rcuGpDone'),
    rcuGpReq: $('rcuGpReq'),
    rcuGpState: $('rcuGpState'),
    rcuHartMatrix: $('rcuHartMatrix'),

    // Tab 04: Memory / Buddy / Magazines
    pmmFreeSummary: $('pmmFreeSummary'),
    buddyPyramid: $('buddyPyramid'),
    buddyCalcSample: $('buddyCalcSample'),
    kallocHitRate: $('kallocHitRate'),
    magHeatmap: $('magHeatmap'),
    kaHits: $('kaHits'),
    kaRefills: $('kaRefills'),
    kaActive: $('kaActive'),

    // Tab 05: VirtIO / PLIC
    virtioChain: $('virtioChain'),
    vioReads: $('vioReads'),
    vioWrites: $('vioWrites'),
    vioIrqs: $('vioIrqs'),
    vioSector: $('vioSector'),
    virtioHexDump: $('virtioHexDump'),

    // Right Column: Flux Scope, Events, UART0
    fluxCanvas: $('fluxCanvas'),
    rateSw: $('rateSw'),
    rateIpi: $('rateIpi'),
    rateHits: $('rateHits'),
    eventCountBadge: $('eventCountBadge'),
    eventFeed: $('eventFeed'),
    btnClearConsole: $('btnClearConsole'),
    uartLog: $('uartLog'),
    uartForm: $('uartForm'),
    uartInput: $('uartInput'),
  };

  /* =========================================================================
   * Formatting Helpers
   * ========================================================================= */
  const numFmt = new Intl.NumberFormat('en-US');

  function fmtNum(n) {
    const v = Number(n);
    return Number.isFinite(v) ? numFmt.format(Math.round(v)) : '0';
  }

  function fmtShortCycles(cyc) {
    const v = Number(cyc) || 0;
    if (v >= 1e9) return `${(v / 1e9).toFixed(2)}G cyc`;
    if (v >= 1e6) return `${(v / 1e6).toFixed(2)}M cyc`;
    if (v >= 1e3) return `${(v / 1e3).toFixed(1)}K cyc`;
    return `${Math.round(v)} cyc`;
  }

  function nowStamp() {
    const d = new Date();
    const hh = String(d.getHours()).padStart(2, '0');
    const mm = String(d.getMinutes()).padStart(2, '0');
    const ss = String(d.getSeconds()).padStart(2, '0');
    return `${hh}:${mm}:${ss}`;
  }

  function escHtml(str) {
    return String(str)
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;');
  }

  /* =========================================================================
   * WebAudio Hardware Telemetry Synthesizer (Zero External Assets)
   * ========================================================================= */
  class CyberSynth {
    constructor() {
      this.enabled = false;
      this.ctx = null;
      this.master = null;
      this.lastStealMs = 0;
      this.lastIpiMs = 0;
      this.lastCowMs = 0;
    }

    ensureContext() {
      if (!this.ctx) {
        const AudioCtx = window.AudioContext || window.webkitAudioContext;
        if (!AudioCtx) return false;
        this.ctx = new AudioCtx();
        this.master = this.ctx.createGain();
        this.master.gain.value = 0.09;
        this.master.connect(this.ctx.destination);
      }
      if (this.ctx.state === 'suspended') {
        this.ctx.resume().catch(() => {});
      }
      return true;
    }

    toggle() {
      this.enabled = !this.enabled;
      if (this.enabled && this.ensureContext()) {
        this._tone(260, 520, 0.07, 'triangle', 0.45, 0);
        this._tone(520, 780, 0.08, 'sine', 0.35, 0.06);
      }
      return this.enabled;
    }

    _tone(fStart, fEnd, durSec, type = 'sine', vol = 0.4, delaySec = 0) {
      if (!this.enabled || !this.ensureContext()) return;
      const t0 = this.ctx.currentTime + delaySec;
      const osc = this.ctx.createOscillator();
      const gain = this.ctx.createGain();
      osc.type = type;
      osc.frequency.setValueAtTime(Math.max(30, fStart), t0);
      if (fEnd !== fStart) {
        osc.frequency.exponentialRampToValueAtTime(Math.max(30, fEnd), t0 + durSec);
      }
      gain.gain.setValueAtTime(0.0001, t0);
      gain.gain.linearRampToValueAtTime(vol, t0 + 0.006);
      gain.gain.exponentialRampToValueAtTime(0.0001, t0 + durSec);
      osc.connect(gain);
      gain.connect(this.master);
      osc.start(t0);
      osc.stop(t0 + durSec + 0.01);
    }

    click() {
      this._tone(980, 320, 0.028, 'triangle', 0.32);
    }

    dispatch() {
      this._tone(310, 620, 0.055, 'sawtooth', 0.25, 0);
      this._tone(620, 930, 0.065, 'sine', 0.28, 0.045);
    }

    steal() {
      const now = performance.now();
      if (now - this.lastStealMs < 95) return;
      this.lastStealMs = now;
      this._tone(420, 840, 0.075, 'triangle', 0.26);
    }

    ipi() {
      const now = performance.now();
      if (now - this.lastIpiMs < 110) return;
      this.lastIpiMs = now;
      this._tone(1480, 880, 0.05, 'sine', 0.22);
    }

    cow() {
      const now = performance.now();
      if (now - this.lastCowMs < 130) return;
      this.lastCowMs = now;
      this._tone(165, 58, 0.11, 'sawtooth', 0.38);
      this._tone(740, 510, 0.06, 'sine', 0.2, 0.02);
    }

    dma() {
      this._tone(480, 480, 0.045, 'sine', 0.26, 0);
      this._tone(720, 720, 0.065, 'triangle', 0.26, 0.05);
    }

    complete() {
      this._tone(523.25, 523.25, 0.055, 'sine', 0.24, 0);
      this._tone(659.25, 659.25, 0.075, 'sine', 0.24, 0.05);
    }
  }

  const synth = new CyberSynth();

  /* =========================================================================
   * Application State
   * ========================================================================= */
  const FLUX_HISTORY_LEN = 88;

  const state = {
    mode: 'connecting', // 'live' | 'twin' | 'rebooting' | 'connecting'
    liveConnected: false,
    qemuRunning: false,
    lastLiveTelemMs: 0,
    rebootUntilMs: 0,
    currentSmp: 4,

    selectedHart: 0,
    selectedBuddyOrder: 2,
    swtchStep: 0,
    cowStep: 0,
    cowAnimTimer: null,
    virtioPulseTimer: null,

    autopilot: false,
    autopilotTimer: null,
    autopilotIdx: 0,

    prevTelem: null,
    prevTelemTimeSec: 0,
    latestTelem: null,
    latestTasks: [],
    eventCount: 0,
    runningDirectives: new Map(), // cmd -> timeoutId

    rates: { sw: 0, ipi: 0, hits: 0, cow: 0 },
    fluxHistory: {
      sw: new Array(FLUX_HISTORY_LEN).fill(0),
      ipi: new Array(FLUX_HISTORY_LEN).fill(0),
      hits: new Array(FLUX_HISTORY_LEN).fill(0),
    },

    particles: [],
    lastEventBurstMs: {},
    hartHitBoxes: [],
    hoveredHart: -1,

    uartHistory: [],
    uartHistIdx: -1,

    // Cached DOM structural counts for zero-thrash in-place patching
    builtDequeHarts: 0,
    builtRcuHarts: 0,
    builtMagHarts: 0,
    builtBuddyRows: false,
  };

  /* =========================================================================
   * Hardware-Accurate Local Silicon Twin Simulator (5 Hz Fallback)
   * ========================================================================= */
  function decomposeBuddyOrders(freePages, extraCarve = false) {
    const orders = new Array(11).fill(0);
    let rem = Math.max(0, Math.floor(freePages));
    orders[10] = Math.floor(rem / 1024);
    rem %= 1024;
    for (let o = 9; o >= 0; o--) {
      const sz = 1 << o;
      if (rem >= sz) {
        orders[o] = 1;
        rem -= sz;
      }
    }
    // Split a high-order block downward so lower orders display realistic pools
    // while strictly preserving sum(orders[o] * 2^o) === freePages.
    const cascadeStart = extraCarve ? 9 : 7;
    for (let o = cascadeStart; o >= 1; o--) {
      if (orders[o] > 0) {
        orders[o] -= 1;
        orders[o - 1] += 2;
      }
    }
    if (extraCarve && orders[10] > 2) {
      orders[10] -= 1;
      orders[9] += 1;
      orders[8] += 1;
      orders[7] += 1;
      orders[6] += 2;
    }
    return orders;
  }

  class SiliconTwin {
    constructor(smp = 4) {
      this.smp = smp;
      this.streamEnabled = true;
      this.timer = null;
      this.activeJob = null;
      this.jobQueue = [];
      this.nextTid = 2;
      this.diskSeq = 1;
      this.reset(smp, false);
    }

    reset(smp = this.smp, emitBanner = true) {
      this.smp = smp === 8 ? 8 : 4;
      this.nextTid = 2;
      this.activeJob = null;
      this.jobQueue = [];
      this.ticks = 24;
      this.cycles = 28400000;
      this.mtime = 240000;
      this.satp = '0x8000000000080205';
      this.cowFaults = 1;
      this.tlbShootdowns = this.smp * 2;
      this.reschedIpis = this.smp;

      this.pmmTotal = 32128;
      this.pmmBaseFree = 31784 - this.smp * 12;
      this.pmmFree = this.pmmBaseFree;
      this.extraCarve = false;

      this.kallocHits = 280;
      this.kallocRefills = 18;
      this.kallocActive = 36 + this.smp * 3;
      this.slabFree = [58, 50, 38, 28, 22, 16, 10, 6];
      this.mags = Array.from({ length: this.smp }, (_, h) =>
        MAG_CLASS_LABELS.map((__, c) => ((h * 5 + c * 3 + 6) % 20) + 4)
      );

      const mask = (1 << this.smp) - 1;
      this.rcu = {
        gp: 4,
        req_gp: 4,
        active: 0,
        target_mask: mask,
        qs_mask: mask,
        pending_mask: 0,
      };

      this.virtio = {
        present: 1,
        reads: 1,
        writes: 0,
        irqs: 1,
        last_sector: 0,
        inflight: 0,
      };

      this.harts = Array.from({ length: this.smp }, (_, id) => ({
        id,
        online: 1,
        noff: 0,
        ticks: Math.floor(this.ticks / this.smp) + (id === 0 ? 2 : 0),
        sw: 18 + id * 4,
        steals: id === 0 ? 0 : 1,
        rq: 0,
        tid: id === 0 ? 1 : 0,
        user: 0,
        task: id === 0 ? 'ovsr_daemon' : 'WFI_IDLE',
        rcu_depth: 0,
        rcu_qs: 4,
        khits: 60 + id * 14,
        rq_tids: [],
      }));

      this.daemonRuns = 24;
      this.extraTasks = [];

      if (emitBanner) {
        appendConsoleLine({
          ts: nowStamp(),
          line: `[twin] Cold-booting RV64GC Silicon Twin (${this.smp} harts, Sv39 MMU, 128 MiB DRAM)...`,
          source: 'bridge',
        });
        appendConsoleLine({
          ts: nowStamp(),
          line: `[overseer] PANOPTICON-RV64 Silicon Overseer online on hart 0 (Silicon Twin // ${this.smp} harts)`,
          source: 'uart',
        });
      }
    }

    start() {
      if (this.timer) return;
      this.step();
      this.timer = window.setInterval(() => this.step(), 200);
    }

    stop() {
      if (this.timer) {
        window.clearInterval(this.timer);
        this.timer = null;
      }
    }

    allocTid() {
      const t = this.nextTid++;
      if (this.nextTid > 9999) this.nextTid = 2;
      return t;
    }

    executeCommand(rawCmd) {
      const cmd = String(rawCmd || '').trim();
      if (!cmd) return;

      if (cmd !== 'telem' && cmd !== 'tasks' && cmd !== 'status') {
        appendConsoleLine({ ts: nowStamp(), line: `overseer> ${cmd}`, source: 'tx' });
      }

      if (cmd === 'help') {
        const lines = [
          '--- PANOPTICON-RV64 // OVERSEER KERNEL DIRECTIVES ---',
          '  telem / status : Emit full @TELEM JSON hardware snapshot',
          '  tasks          : Emit @TASKS table of kernel & user threads',
          '  stream on|off  : Toggle live 5.0 Hz @TELEM serial telemetry',
          '  steal          : Inject 16 drones on Hart 0 -> work-stealing raid',
          '  lockwar        : Ticket Spinlock vs 64B MCS Queue Lock crucible',
          '  rcu            : Epoch RCU concurrent reader/writer purge',
          '  tlb            : CLINT MSIP cross-hart TLB shootdown blitz',
          '  cow            : U-Mode clone & Copy-on-Write page fault storm',
          '  matmul         : Fork-join parallel matrix multiply engine',
          '  buddy          : Binary Buddy split/coalesce & slab magazine surge',
          '  disk           : VirtIO-MMIO chained 3-descriptor DMA sector probe',
        ];
        lines.forEach((line) => appendConsoleLine({ ts: nowStamp(), line, source: 'uart' }));
        return;
      }

      if (cmd === 'telem' || cmd === 'status') {
        handleTelemetry(this.buildTelemSnapshot(), false);
        return;
      }

      if (cmd === 'tasks') {
        handleTasks(this.buildTasksSnapshot());
        return;
      }

      if (cmd === 'stream on') {
        this.streamEnabled = true;
        appendConsoleLine({ ts: nowStamp(), line: '[overseer] live @TELEM stream ENABLED', source: 'uart' });
        handleTelemetry(this.buildTelemSnapshot(), false);
        handleTasks(this.buildTasksSnapshot());
        return;
      }

      if (cmd === 'stream off') {
        this.streamEnabled = false;
        appendConsoleLine({ ts: nowStamp(), line: '[overseer] live @TELEM stream PAUSED', source: 'uart' });
        return;
      }

      if (DIRECTIVE_ORDER.includes(cmd)) {
        this.enqueueDirective(cmd);
        return;
      }

      appendConsoleLine({
        ts: nowStamp(),
        line: `[overseer] unknown directive '${cmd}' (type 'help')`,
        source: 'uart',
      });
    }

    enqueueDirective(type) {
      const job = { type, step: 0, totalSteps: this._stepsFor(type), meta: {} };
      if (!this.activeJob) {
        this.activeJob = job;
        this._initJob(job);
        handleTelemetry(this.buildTelemSnapshot(), false);
        handleTasks(this.buildTasksSnapshot());
      } else {
        this.jobQueue.push(job);
      }
    }

    _stepsFor(type) {
      switch (type) {
        case 'steal':
          return 5;
        case 'rcu':
          return 4;
        case 'matmul':
          return 4;
        case 'lockwar':
          return 3;
        case 'cow':
          return 3;
        case 'tlb':
          return 3;
        case 'buddy':
          return 3;
        case 'disk':
          return 2;
        default:
          return 2;
      }
    }

    _initJob(job) {
      const n = this.smp;
      if (job.type === 'steal') {
        const tids = Array.from({ length: 16 }, () => this.allocTid());
        job.meta.tids = tids;
        job.meta.perHartSteals = new Array(n).fill(0);
        job.meta.swDelta = 0;
        this.extraTasks = tids.map((tid, idx) => ({
          tid,
          name: 'steal_drone',
          state: idx === 0 ? 'RUNNING' : 'RUNNABLE',
          hart: 0,
          user: 0,
          runs: 1,
          stolen: 0,
          sz: 0,
        }));
        this.harts[0].task = 'steal_drone';
        this.harts[0].tid = tids[0];
        this.harts[0].user = 0;
        this.harts[0].rq = 15;
        this.harts[0].rq_tids = tids.slice(1, 7);
        appendConsoleLine({
          ts: nowStamp(),
          line: '[overseer] DIRECTIVE::STEAL_SWARM -> injected 16 drones onto HART-0 deque',
          source: 'uart',
        });
      } else if (job.type === 'lockwar') {
        this.extraTasks = Array.from({ length: n }, (_, h) => ({
          tid: this.allocTid(),
          name: 'ticket_war',
          state: 'RUNNING',
          hart: h,
          user: 0,
          runs: 4,
          stolen: 0,
          sz: 0,
        }));
      } else if (job.type === 'rcu') {
        job.meta.gpStart = this.rcu.gp;
        const readers = Array.from({ length: 12 }, (_, i) => ({
          tid: this.allocTid(),
          name: 'rcu_scanner',
          state: i < n - 1 ? 'RUNNING' : 'RUNNABLE',
          hart: i % n,
          user: 0,
          runs: 6,
          stolen: i >= n ? 1 : 0,
          sz: 0,
        }));
        const writer = {
          tid: this.allocTid(),
          name: 'rcu_mutator',
          state: 'RUNNING',
          hart: 0,
          user: 0,
          runs: 3,
          stolen: 0,
          sz: 0,
        };
        this.extraTasks = [writer, ...readers];
      } else if (job.type === 'tlb') {
        job.meta.sdStart = this.tlbShootdowns;
        this.extraTasks = Array.from({ length: n }, (_, h) => ({
          tid: this.allocTid(),
          name: 'tlb_shooter',
          state: 'RUNNING',
          hart: h,
          user: 0,
          runs: 3,
          stolen: 0,
          sz: 0,
        }));
      } else if (job.type === 'cow') {
        job.meta.cowStart = this.cowFaults;
        this.extraTasks = Array.from({ length: 3 }, (_, i) => ({
          tid: this.allocTid(),
          name: 'u_cow_clone',
          state: 'RUNNING',
          hart: (i + 1) % n,
          user: 1,
          runs: 2,
          stolen: i > 0 ? 1 : 0,
          sz: 12288,
        }));
      } else if (job.type === 'matmul') {
        appendConsoleLine({
          ts: nowStamp(),
          line: `[overseer] DIRECTIVE::PAR_MATMUL -> executing 144x144 1-hart vs ${n}-hart fork-join...`,
          source: 'uart',
        });
        this.extraTasks = Array.from({ length: n * 2 }, (_, i) => ({
          tid: this.allocTid(),
          name: 'par_matmul',
          state: i < n ? 'RUNNING' : 'RUNNABLE',
          hart: i % n,
          user: 0,
          runs: 5,
          stolen: i >= n ? 1 : 0,
          sz: 0,
        }));
      } else if (job.type === 'buddy') {
        this.pmmFree = this.pmmBaseFree - 127;
        this.extraCarve = true;
        this.kallocActive += 64;
      } else if (job.type === 'disk') {
        this.virtio.inflight = 1;
      }
    }

    step() {
      const n = this.smp;
      this.ticks += 18;
      this.mtime += 180000;
      this.cycles += 16500000 + Math.floor(Math.random() * 2500000);
      this.daemonRuns += 1;

      const fullMask = (1 << n) - 1;

      // Baseline background tick activity across harts
      for (let h = 0; h < n; h++) {
        const hart = this.harts[h];
        hart.ticks += Math.floor(18 / n) + (this.ticks % n === h ? 1 : 0);
        hart.sw += h === 0 ? 2 : 1;
        hart.noff = 0;
        hart.rcu_depth = 0;
        hart.rcu_qs = this.rcu.gp;
      }
      this.kallocHits += 3 + (this.ticks % 4);

      if (this.activeJob) {
        this._stepActiveJob(this.activeJob);
      } else {
        // Quiet idle substrate state
        for (let h = 0; h < n; h++) {
          const hart = this.harts[h];
          hart.rq = 0;
          hart.rq_tids = [];
          hart.user = 0;
          if (h === this.ticks % n) {
            hart.tid = 1;
            hart.task = 'ovsr_daemon';
          } else {
            hart.tid = 0;
            hart.task = 'WFI_IDLE';
          }
        }
        this.rcu.active = 0;
        this.rcu.req_gp = this.rcu.gp;
        this.rcu.target_mask = fullMask;
        this.rcu.qs_mask = fullMask;
        this.rcu.pending_mask = 0;
        this.virtio.inflight = 0;
      }

      if (this.streamEnabled) {
        handleTelemetry(this.buildTelemSnapshot(), false);
        if (this.ticks % 72 === 0) {
          handleTasks(this.buildTasksSnapshot());
        }
      }
    }

    _stepActiveJob(job) {
      const n = this.smp;
      const fullMask = (1 << n) - 1;
      job.step += 1;
      this.cycles += 9200000;

      if (job.type === 'steal') {
        const rem = Math.max(0, 15 - job.step * Math.ceil(15 / (job.totalSteps - 1)));
        const tids = job.meta.tids;
        for (let h = 0; h < n; h++) {
          const hart = this.harts[h];
          const droneIdx = (job.step * n + h) % tids.length;
          hart.tid = tids[droneIdx];
          hart.task = 'steal_drone';
          hart.user = 0;
          const swAdd = 16 + Math.floor(Math.random() * 8);
          hart.sw += swAdd;
          job.meta.swDelta += swAdd;

          if (h > 0 && job.step < job.totalSteps) {
            const st = job.step <= 3 ? 1 + (h % 2) : h === 1 ? 1 : 0;
            hart.steals += st;
            job.meta.perHartSteals[h] += st;
          }
        }
        this.harts[0].rq = rem;
        this.harts[0].rq_tids = tids.slice(16 - rem, Math.min(16, 16 - rem + 6));
        this.reschedIpis += n - 1;

        this.extraTasks.forEach((t, idx) => {
          t.hart = idx % n;
          t.runs += 6;
          t.stolen = idx > 0 ? 1 + (idx % 2) : 0;
          t.state = idx < n ? 'RUNNING' : rem > 0 ? 'RUNNABLE' : 'SLEEPING';
        });

        if (job.step >= job.totalSteps) {
          const stealsDelta = job.meta.perHartSteals.reduce((a, b) => a + b, 0);
          const cyc = 8420000 + n * 610000 + Math.floor(Math.random() * 350000);
          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] STEAL_SWARM complete: steals=+${stealsDelta} ctx_sw=+${job.meta.swDelta} cycles=${cyc}`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'steal',
            workers: 16,
            steals_delta: stealsDelta,
            sw_delta: job.meta.swDelta,
            cycles: cyc,
            per_hart_steals: job.meta.perHartSteals,
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'lockwar') {
        const isMcsPhase = job.step >= 2;
        for (let h = 0; h < n; h++) {
          const hart = this.harts[h];
          hart.task = isMcsPhase ? 'mcs_war' : 'ticket_war';
          hart.tid = this.extraTasks[h] ? this.extraTasks[h].tid : h + 10;
          hart.noff = 1;
          hart.sw += 12;
          if (this.extraTasks[h]) {
            this.extraTasks[h].name = hart.task;
            this.extraTasks[h].runs += 4;
          }
        }
        if (job.step >= job.totalSteps) {
          const ops = n * 5000;
          const ticketCyc = (n === 8 ? 22400000 : 7150000) + Math.floor(Math.random() * 480000);
          const mcsCyc = (n === 8 ? 5840000 : 3180000) + Math.floor(Math.random() * 240000);
          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] LOCK_CRUCIBLE complete: ops=${ops} ticket_cyc=${ticketCyc} mcs_cyc=${mcsCyc}`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'lockwar',
            harts: n,
            ops,
            ticket_cyc: ticketCyc,
            mcs_cyc: mcsCyc,
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'rcu') {
        this.rcu.gp += 4;
        this.rcu.req_gp = this.rcu.gp + 1;
        this.rcu.active = 1;
        this.rcu.target_mask = fullMask;
        // Partial QS mask while readers hold rcu_read_lock()
        const holdHart = job.step % n;
        this.rcu.qs_mask = fullMask & ~(1 << holdHart);
        this.rcu.pending_mask = (1 << 0) | (1 << ((holdHart + 1) % n));

        for (let h = 0; h < n; h++) {
          const hart = this.harts[h];
          hart.task = h === 0 && job.step % 2 === 0 ? 'rcu_mutator' : 'rcu_scanner';
          hart.tid = this.extraTasks[h] ? this.extraTasks[h].tid : h + 20;
          hart.rcu_depth = h === holdHart ? 2 : h % 2 === 0 ? 1 : 0;
          hart.rcu_qs = h === holdHart ? this.rcu.gp - 1 : this.rcu.gp;
          hart.rq = h === 0 ? 2 : 1;
          hart.rq_tids = this.extraTasks.slice(h + 1, h + 3).map((t) => t.tid);
          hart.sw += 18;
        }
        this.kallocHits += 14;

        if (job.step >= job.totalSteps) {
          this.rcu.gp = job.meta.gpStart + 15;
          this.rcu.req_gp = this.rcu.gp;
          this.rcu.active = 0;
          this.rcu.qs_mask = fullMask;
          this.rcu.pending_mask = 0;
          const cyc = 9180000 + Math.floor(Math.random() * 450000);
          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] RCU_PURGE complete: gp ${job.meta.gpStart}->${this.rcu.gp} reads=3600 sync=7 async=7`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'rcu',
            readers: 12,
            epochs: 14,
            gp_start: job.meta.gpStart,
            gp_end: this.rcu.gp,
            reads: 3600,
            sync_reclaimed: 7,
            async_reclaimed: 7,
            cycles: cyc,
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'tlb') {
        const waveShootdowns = n * (n - 1) * 4;
        this.tlbShootdowns += waveShootdowns;
        this.reschedIpis += n;
        for (let h = 0; h < n; h++) {
          const hart = this.harts[h];
          hart.task = 'tlb_shooter';
          hart.tid = this.extraTasks[h] ? this.extraTasks[h].tid : h + 30;
          hart.noff = 1;
          hart.sw += 10;
        }
        if (job.step >= job.totalSteps) {
          const delta = this.tlbShootdowns - job.meta.sdStart;
          const cyc = 2240000 + n * 310000 + Math.floor(Math.random() * 190000);
          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] TLB_SHOOTDOWN_BLITZ complete: +${delta} remote sfence.vma shootdowns (${cyc} cyc)`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'tlb',
            harts: n,
            shootdowns_delta: delta,
            total_shootdowns: this.tlbShootdowns,
            cycles: cyc,
            sample_va: '0x80024000',
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'cow') {
        this.cowFaults += 2;
        this.tlbShootdowns += n - 1;
        for (let i = 0; i < 3; i++) {
          const h = (i + job.step) % n;
          const hart = this.harts[h];
          hart.task = 'u_cow_clone';
          hart.tid = this.extraTasks[i].tid;
          hart.user = 1;
          hart.sw += 8;
        }
        if (job.step >= job.totalSteps) {
          const delta = this.cowFaults - job.meta.cowStart;
          const cyc = 1960000 + Math.floor(Math.random() * 210000);
          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] U_MODE_COW_CLONE complete: clones=3 cow_faults=+${delta} (total=${this.cowFaults})`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'cow',
            clones: 3,
            cow_delta: delta,
            total_cow: this.cowFaults,
            cycles: cyc,
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'matmul') {
        for (let h = 0; h < n; h++) {
          const hart = this.harts[h];
          hart.task = 'par_matmul';
          hart.tid = this.extraTasks[h].tid;
          hart.user = 0;
          hart.rq = job.step < job.totalSteps ? (h === 0 ? 3 : 1) : 0;
          hart.rq_tids =
            hart.rq > 0 ? this.extraTasks.slice(n, n + hart.rq).map((t) => t.tid) : [];
          hart.sw += 14;
          if (h > 0 && job.step <= 2) hart.steals += 1;
        }
        if (job.step >= job.totalSteps) {
          const seqCyc = 19420000 + Math.floor(Math.random() * 420000);
          const parCyc =
            Math.round(seqCyc / (n === 8 ? 5.95 : 3.42)) + Math.floor(Math.random() * 120000);
          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] PAR_MATMUL 144x144 verified=1 seq_cyc=${seqCyc} par_cyc=${parCyc} seq_ticks=19 par_ticks=${n === 8 ? 3 : 6}`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'matmul',
            dim: 144,
            seq_cyc: seqCyc,
            par_cyc: parCyc,
            seq_ticks: 19,
            par_ticks: n === 8 ? 3 : 6,
            verified: 1,
            checksum: '0x7c9e42b108fa35d1',
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'buddy') {
        this.kallocHits += 22;
        this.kallocRefills += job.step === 1 ? 3 : 1;
        this.harts[0].task = 'ovsr_daemon';
        this.harts[0].tid = 1;
        for (let h = 0; h < n; h++) {
          for (let c = 0; c < 8; c++) {
            this.mags[h][c] = Math.min(32, Math.max(2, this.mags[h][c] + (job.step === 1 ? 5 : -2)));
          }
        }
        if (job.step >= job.totalSteps) {
          this.pmmFree = this.pmmBaseFree;
          this.extraCarve = false;
          this.kallocActive = 36 + n * 3;
          const cyc = 864000 + Math.floor(Math.random() * 90000);
          appendConsoleLine({
            ts: nowStamp(),
            line: '[overseer] BUDDY_SLAB_SURGE complete: carved=127 pages, coalesced_leak=0, fast_hits=+64',
            source: 'uart',
          });
          handleHwEvent({
            type: 'buddy',
            alloc_pages: 127,
            leaked: 0,
            hits_delta: 64,
            refills_delta: 4,
            cycles: cyc,
            ts: nowStamp(),
          });
          this._finishJob();
        }
        return;
      }

      if (job.type === 'disk') {
        const seq = this.diskSeq;
        const sector = 4 + (seq % 28);
        this.virtio.last_sector = sector;
        this.harts[0].task = 'ovsr_daemon';
        this.harts[0].tid = 1;

        if (job.step >= job.totalSteps) {
          this.diskSeq += 1;
          this.virtio.writes += 1;
          this.virtio.reads += 1;
          this.virtio.irqs += 2;
          this.virtio.inflight = 0;

          // Match monitor.c exact 24+8 byte seal payload
          const prefix = `PANOPTICON-RV64//DMA-SEAL#${String(Math.floor(seq / 10) % 10)}${String(seq % 10)}`;
          const bytes = [];
          for (let i = 0; i < 32; i++) {
            if (i < prefix.length) {
              bytes.push(prefix.charCodeAt(i));
            } else {
              bytes.push(((i * 73) ^ (seq * 19) ^ 0xa7) & 0xff);
            }
          }
          const hex = bytes.map((b) => b.toString(16).padStart(2, '0')).join('');
          const cyc = 618000 + Math.floor(Math.random() * 75000);

          appendConsoleLine({
            ts: nowStamp(),
            line: `[overseer] VIRTIO_DMA_PROBE sector=${sector} verified=1 irqs=${this.virtio.irqs} (${cyc} cyc)`,
            source: 'uart',
          });
          handleHwEvent({
            type: 'disk',
            sector,
            verified: 1,
            reads: this.virtio.reads,
            writes: this.virtio.writes,
            irqs: this.virtio.irqs,
            cycles: cyc,
            hex,
            ts: nowStamp(),
          });
          this._finishJob();
        }
      }
    }

    _finishJob() {
      this.extraTasks = [];
      for (let h = 0; h < this.smp; h++) {
        this.harts[h].rq = 0;
        this.harts[h].rq_tids = [];
        this.harts[h].user = 0;
        this.harts[h].noff = 0;
        this.harts[h].rcu_depth = 0;
      }
      if (this.jobQueue.length > 0) {
        this.activeJob = this.jobQueue.shift();
        this._initJob(this.activeJob);
      } else {
        this.activeJob = null;
      }
      handleTasks(this.buildTasksSnapshot());
    }

    buildTelemSnapshot() {
      let totalSw = 0;
      let totalSteals = 0;
      for (let h = 0; h < this.smp; h++) {
        totalSw += this.harts[h].sw;
        totalSteals += this.harts[h].steals;
      }
      const tasks = this.buildTasksSnapshot();
      const counts = { running: 0, runnable: 0, sleeping: 0, zombie: 0, user: 0 };
      tasks.forEach((t) => {
        if (t.state === 'RUNNING') counts.running++;
        else if (t.state === 'RUNNABLE') counts.runnable++;
        else if (t.state === 'SLEEPING') counts.sleeping++;
        else if (t.state === 'ZOMBIE') counts.zombie++;
        if (t.user) counts.user++;
      });

      return {
        ticks: this.ticks,
        cycles: this.cycles,
        mtime: this.mtime,
        online_harts: this.smp,
        online_mask: (1 << this.smp) - 1,
        satp: this.satp,
        cow_faults: this.cowFaults,
        tlb_shootdowns: this.tlbShootdowns,
        resched_ipis: this.reschedIpis,
        ctx_switches: totalSw,
        steals: totalSteals,
        pmm: {
          total: this.pmmTotal,
          free: this.pmmFree,
          orders: decomposeBuddyOrders(this.pmmFree, this.extraCarve),
        },
        kalloc: {
          hits: this.kallocHits,
          refills: this.kallocRefills,
          active: this.kallocActive,
          slab_free: [...this.slabFree],
          mags: this.mags.map((row) => [...row]),
        },
        rcu: { ...this.rcu },
        virtio: { ...this.virtio },
        task_counts: counts,
        harts: this.harts.map((h) => ({ ...h, rq_tids: [...h.rq_tids] })),
        host_ts: Date.now() / 1000,
      };
    }

    buildTasksSnapshot() {
      const daemonHart = this.harts.find((h) => h.tid === 1);
      const base = [
        {
          tid: 1,
          name: 'ovsr_daemon',
          state: daemonHart ? 'RUNNING' : 'SLEEPING',
          hart: daemonHart ? daemonHart.id : 0,
          user: 0,
          runs: this.daemonRuns,
          stolen: 2,
          sz: 0,
        },
      ];
      return [...base, ...this.extraTasks.map((t) => ({ ...t }))];
    }
  }

  const twin = new SiliconTwin(4);

  /* =========================================================================
   * SSE Live Link & Seamless Twin Mode Switcher
   * ========================================================================= */
  let eventSource = null;

  function setLinkMode(mode, smpCount) {
    state.mode = mode;
    const n = smpCount || state.currentSmp || 4;
    if (!dom.linkStatusPill || !dom.linkPulseDot || !dom.linkStatusText) return;

    dom.linkStatusPill.classList.remove('live', 'twin', 'sim', 'offline');
    dom.linkPulseDot.classList.remove('live', 'twin', 'sim', 'offline');

    if (mode === 'live') {
      dom.linkStatusPill.classList.add('live');
      dom.linkPulseDot.classList.add('live');
      dom.linkStatusText.textContent = `LIVE QEMU RV64GC // ${n} HARTS`;
    } else if (mode === 'rebooting') {
      dom.linkStatusPill.classList.add('twin');
      dom.linkPulseDot.classList.add('twin');
      dom.linkStatusText.textContent = `BOOTING RV64GC // ${n} HARTS...`;
    } else {
      dom.linkStatusPill.classList.add('twin', 'sim');
      dom.linkPulseDot.classList.add('twin', 'sim');
      dom.linkStatusText.textContent = 'SILICON TWIN SIMULATOR';
    }
  }

  function syncSmpButtons(smp) {
    const is8 = Number(smp) === 8;
    state.currentSmp = is8 ? 8 : 4;
    if (dom.btnSmp4) dom.btnSmp4.classList.toggle('active', !is8);
    if (dom.btnSmp8) dom.btnSmp8.classList.toggle('active', is8);
    if (state.selectedHart >= state.currentSmp) {
      state.selectedHart = 0;
    }
  }

  function activateTwinFallback(reasonLine) {
    if (state.mode === 'twin' && twin.timer) return;
    setLinkMode('twin', twin.smp);
    if (reasonLine) {
      appendConsoleLine({ ts: nowStamp(), line: reasonLine, source: 'bridge' });
    }
    twin.start();
    handleTasks(twin.buildTasksSnapshot());
  }

  function connectLiveSSE() {
    if (window.location.protocol === 'file:') {
      activateTwinFallback(
        '[twin] Offline file:// protocol detected — engaging 5 Hz Silicon Twin Simulator.'
      );
      return;
    }

    try {
      eventSource = new EventSource('/api/events');
    } catch (_err) {
      activateTwinFallback('[twin] SSE unavailable — engaging 5 Hz Silicon Twin Simulator.');
      return;
    }

    // Watchdog: if QEMU is stopped or bridge doesn't deliver telemetry promptly, engage Twin
    window.setInterval(() => {
      const now = Date.now();
      if (now < state.rebootUntilMs) return;
      if (state.mode === 'live' && now - state.lastLiveTelemMs > 3800) {
        state.qemuRunning = false;
        activateTwinFallback(
          '[twin] Live QEMU @TELEM heartbeat paused — seamless Silicon Twin engaged.'
        );
      } else if (state.mode === 'connecting' && now - state.lastLiveTelemMs > 1800) {
        activateTwinFallback();
      }
    }, 1000);

    eventSource.addEventListener('init', (e) => {
      try {
        const snap = JSON.parse(e.data);
        state.liveConnected = true;
        if (snap.status) {
          state.qemuRunning = Boolean(snap.status.qemu_running);
          if (snap.status.smp) {
            syncSmpButtons(snap.status.smp);
            if (twin.smp !== state.currentSmp) twin.reset(state.currentSmp, false);
          }
        }
        if (Array.isArray(snap.console)) {
          snap.console.forEach((entry) => appendConsoleLine(entry));
        }
        if (Array.isArray(snap.events)) {
          snap.events.forEach((ev) => handleHwEvent(ev, true));
        }
        if (Array.isArray(snap.tasks) && snap.tasks.length > 0) {
          handleTasks(snap.tasks);
        }
        if (snap.telem && state.qemuRunning) {
          handleTelemetry(snap.telem, true);
        } else if (!state.qemuRunning) {
          activateTwinFallback(
            '[twin] Host QEMU not active — running local Silicon Twin Simulator until live stream arrives.'
          );
        }
      } catch (_err) {
        // Ignore malformed init frame
      }
    });

    eventSource.addEventListener('telem', (e) => {
      try {
        const telem = JSON.parse(e.data);
        handleTelemetry(telem, true);
      } catch (_err) {
        // Ignore malformed telem frame
      }
    });

    eventSource.addEventListener('tasks', (e) => {
      try {
        const tasks = JSON.parse(e.data);
        handleTasks(tasks);
      } catch (_err) {
        // Ignore malformed tasks frame
      }
    });

    eventSource.addEventListener('hw_event', (e) => {
      try {
        const ev = JSON.parse(e.data);
        handleHwEvent(ev, false);
      } catch (_err) {
        // Ignore malformed hw_event frame
      }
    });

    eventSource.addEventListener('console', (e) => {
      try {
        const entry = JSON.parse(e.data);
        appendConsoleLine(entry);
      } catch (_err) {
        // Ignore malformed console frame
      }
    });

    eventSource.addEventListener('status', (e) => {
      try {
        const st = JSON.parse(e.data);
        state.qemuRunning = Boolean(st.qemu_running);
        if (st.smp) {
          syncSmpButtons(st.smp);
        }
        if (!state.qemuRunning && Date.now() >= state.rebootUntilMs) {
          activateTwinFallback();
        }
      } catch (_err) {
        // Ignore malformed status frame
      }
    });

    eventSource.onerror = () => {
      state.liveConnected = false;
      if (Date.now() >= state.rebootUntilMs) {
        activateTwinFallback();
      }
    };
  }

  /* =========================================================================
   * Command & Reboot Dispatch (Live REST -> Automatic Twin Fallback)
   * ========================================================================= */
  async function sendCommand(rawCmd) {
    const cmd = String(rawCmd || '').trim();
    if (!cmd) return;

    if (state.mode === 'live' && window.location.protocol !== 'file:') {
      try {
        const res = await fetch('/api/cmd', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ cmd }),
        });
        const data = await res.json().catch(() => ({}));
        if (res.ok && data.ok) {
          return;
        }
      } catch (_err) {
        // Fall through to Silicon Twin simulator
      }
    }

    // Seamless fallback to Silicon Twin
    if (!twin.timer) {
      activateTwinFallback();
    }
    twin.executeCommand(cmd);
  }

  async function requestReboot(targetSmp) {
    const smp = Number(targetSmp) === 8 ? 8 : 4;
    syncSmpButtons(smp);
    synth.dispatch();

    // Reset baseline delta tracking cleanly for rebooted machine
    state.prevTelem = null;
    state.particles = [];

    if (window.location.protocol !== 'file:') {
      state.rebootUntilMs = Date.now() + 12000;
      setLinkMode('rebooting', smp);
      try {
        const res = await fetch('/api/reboot', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ smp }),
        });
        const data = await res.json().catch(() => ({}));
        if (res.ok && data.ok) {
          twin.stop();
          state.qemuRunning = true;
          state.rebootUntilMs = Date.now() + 4500;
          return;
        }
      } catch (_err) {
        // Fall through to Twin cold reboot
      }
    }

    state.rebootUntilMs = 0;
    setLinkMode('twin', smp);
    twin.reset(smp, true);
    twin.start();
    handleTelemetry(twin.buildTelemSnapshot(), false);
    handleTasks(twin.buildTasksSnapshot());
  }

  /* =========================================================================
   * Telemetry Ingestion, Delta Particle Spawning & UI Synchronization
   * ========================================================================= */
  function handleTelemetry(telem, isLive) {
    if (!telem || typeof telem !== 'object') return;

    if (isLive) {
      state.lastLiveTelemMs = Date.now();
      state.liveConnected = true;
      state.qemuRunning = true;
      state.rebootUntilMs = 0;
      if (twin.timer) twin.stop();
      setLinkMode('live', telem.online_harts || state.currentSmp);
    }

    if (telem.online_harts) {
      syncSmpButtons(telem.online_harts);
    }

    const nowSec = typeof telem.host_ts === 'number' ? telem.host_ts : performance.now() / 1000;
    const prev = state.prevTelem;

    if (prev && telem.ticks >= prev.ticks) {
      const dt = Math.max(0.09, Math.min(2.0, nowSec - state.prevTelemTimeSec || 0.18));
      const swDelta = Math.max(0, (telem.ctx_switches || 0) - (prev.ctx_switches || 0));
      const stealDelta = Math.max(0, (telem.steals || 0) - (prev.steals || 0));
      const tlbDelta = Math.max(0, (telem.tlb_shootdowns || 0) - (prev.tlb_shootdowns || 0));
      const ipiDelta = Math.max(0, (telem.resched_ipis || 0) - (prev.resched_ipis || 0));
      const cowDelta = Math.max(0, (telem.cow_faults || 0) - (prev.cow_faults || 0));
      const hitsDelta = Math.max(
        0,
        ((telem.kalloc && telem.kalloc.hits) || 0) - ((prev.kalloc && prev.kalloc.hits) || 0)
      );
      const irqDelta = Math.max(
        0,
        ((telem.virtio && telem.virtio.irqs) || 0) - ((prev.virtio && prev.virtio.irqs) || 0)
      );

      state.rates.sw = Math.round(swDelta / dt);
      state.rates.ipi = Math.round((stealDelta + tlbDelta + ipiDelta) / dt);
      state.rates.hits = Math.round(hitsDelta / dt);
      state.rates.cow = Math.round(cowDelta / dt);

      pushFluxSample(state.rates.sw, state.rates.ipi, state.rates.hits);
      spawnParticlesFromDeltas(telem, prev, {
        stealDelta,
        tlbDelta,
        ipiDelta,
        cowDelta,
        irqDelta,
      });
    } else {
      pushFluxSample(0, 0, 0);
    }

    state.prevTelem = telem;
    state.prevTelemTimeSec = nowSec;
    state.latestTelem = telem;

    updateMastheadAndKpis(telem);
    updateThreatLevel(telem);
    updateHartInspector(telem);
    updateSchedLab(telem);
    updateVmLabStats(telem);
    updateSyncRcuLab(telem);
    updateMemoryLab(telem);
    updateVirtioLab(telem);
  }

  function pushFluxSample(sw, ipi, hits) {
    state.fluxHistory.sw.push(sw);
    state.fluxHistory.sw.shift();
    state.fluxHistory.ipi.push(ipi);
    state.fluxHistory.ipi.shift();
    state.fluxHistory.hits.push(hits);
    state.fluxHistory.hits.shift();

    if (dom.rateSw) dom.rateSw.textContent = fmtNum(sw);
    if (dom.rateIpi) dom.rateIpi.textContent = fmtNum(ipi);
    if (dom.rateHits) dom.rateHits.textContent = fmtNum(hits);
  }

  function spawnParticlesFromDeltas(telem, prev, deltas) {
    const harts = Array.isArray(telem.harts) ? telem.harts : [];
    const prevHarts = Array.isArray(prev.harts) ? prev.harts : [];
    const n = harts.length;
    if (n === 0) return;

    // 1. Work-Stealing Curved Vectors
    if (deltas.stealDelta > 0) {
      let victim = 0;
      let bestRq = -1;
      harts.forEach((h) => {
        const prevRq = (prevHarts[h.id] && prevHarts[h.id].rq) || 0;
        const score = h.rq + prevRq;
        if (score > bestRq) {
          bestRq = score;
          victim = h.id;
        }
      });

      const thieves = [];
      harts.forEach((h) => {
        const pst = (prevHarts[h.id] && prevHarts[h.id].steals) || 0;
        if (h.steals > pst && h.id !== victim) {
          thieves.push(h.id);
        }
      });
      if (thieves.length === 0) {
        for (let i = 1; i < n && thieves.length < Math.min(3, deltas.stealDelta); i++) {
          thieves.push((victim + i) % n);
        }
      }
      thieves.slice(0, 5).forEach((thiefId, idx) => {
        enqueueParticle({
          kind: 'steal',
          fromHart: victim,
          toHart: thiefId,
          t: -idx * 0.11,
          speed: 0.023,
          label: '+STEAL',
        });
      });
      state.lastEventBurstMs.steal = performance.now();
      synth.steal();
    }

    // 2. CLINT IPI / sfence.vma Laser Beams
    if (deltas.tlbDelta > 0 || deltas.ipiDelta > 1) {
      const tag = deltas.tlbDelta > 0 ? 'SFENCE.VMA' : 'RESCHED IPI';
      const count = Math.min(n, deltas.tlbDelta > 0 ? n : 3);
      for (let i = 0; i < count; i++) {
        enqueueParticle({
          kind: 'ipi',
          toHart: i % n,
          t: -i * 0.07,
          speed: 0.042,
          label: i === 0 ? tag : '',
        });
      }
      state.lastEventBurstMs.tlb = performance.now();
      synth.ipi();
    }

    // 3. Crimson U-Mode CoW Fault Shockwaves
    if (deltas.cowDelta > 0) {
      const userHarts = harts.filter((h) => h.user === 1).map((h) => h.id);
      const targets = userHarts.length > 0 ? userHarts : [1 % n, 2 % n];
      targets.slice(0, 3).forEach((hid, idx) => {
        enqueueParticle({
          kind: 'cow',
          hart: hid,
          t: -idx * 0.14,
          speed: 0.024,
          label: 'SCAUSE=15 CoW',
        });
      });
      state.lastEventBurstMs.cow = performance.now();
      autoAnimateCowPipeline();
      synth.cow();
    }

    // 4. VirtIO PLIC IRQ-1 DMA Pulses
    if (deltas.irqDelta > 0) {
      enqueueParticle({
        kind: 'dma',
        toHart: 0,
        t: 0,
        speed: 0.03,
        label: 'PLIC IRQ-1 DMA',
      });
      state.lastEventBurstMs.disk = performance.now();
      pulseVirtioChain();
      synth.dma();
    }
  }

  function enqueueParticle(p) {
    if (state.particles.length >= 76) {
      state.particles.shift();
    }
    state.particles.push(p);
  }

  /* =========================================================================
   * Masthead, KPI Strip, Threat Level & Hart Inspector Updates
   * ========================================================================= */
  function updateMastheadAndKpis(telem) {
    if (dom.topTicks) dom.topTicks.textContent = fmtNum(telem.ticks);
    if (dom.topSatp && telem.satp) {
      const s = String(telem.satp);
      dom.topSatp.title = `CSR satp = ${s} (MODE=8 Sv39)`;
      dom.topSatp.textContent = s.length > 14 ? `${s.slice(0, 6)}..${s.slice(-5)}` : s;
    }

    if (dom.kpiSw) dom.kpiSw.textContent = fmtNum(telem.ctx_switches);
    if (dom.kpiSteals) dom.kpiSteals.textContent = fmtNum(telem.steals);
    if (dom.kpiTlb) dom.kpiTlb.textContent = fmtNum(telem.tlb_shootdowns);
    if (dom.kpiCow) dom.kpiCow.textContent = fmtNum(telem.cow_faults);
    if (dom.kpiRcu) dom.kpiRcu.textContent = fmtNum(telem.rcu ? telem.rcu.gp : 0);
  }

  function updateThreatLevel(telem) {
    if (!dom.threatPill || !dom.threatLevelText) return;

    const { sw, ipi, hits, cow } = state.rates;
    const runningTasks = (telem.task_counts && telem.task_counts.running) || 0;
    const hasRunningDir = state.runningDirectives.size > 0;

    let cls = 'threat-nominal';
    let label = 'NOMINAL // WFI';

    if (ipi >= 45 || sw >= 620 || cow >= 4 || (telem.rcu && telem.rcu.active)) {
      cls = 'threat-critical';
      label = 'CRITICAL // COHERENCE STORM';
    } else if (ipi >= 4 || sw >= 130 || hits >= 75 || runningTasks > 2 || hasRunningDir) {
      cls = 'threat-elevated';
      label = 'ELEVATED // STEAL FLUX';
    }

    dom.threatPill.classList.remove('threat-nominal', 'threat-elevated', 'threat-critical');
    dom.threatPill.classList.add(cls);
    dom.threatLevelText.textContent = label;
  }

  function updateHartInspector(telem) {
    if (!telem || !Array.isArray(telem.harts) || telem.harts.length === 0) return;
    const h =
      telem.harts.find((item) => item.id === state.selectedHart) || telem.harts[0];
    state.selectedHart = h.id;

    if (dom.hiTitle) dom.hiTitle.textContent = `HART-${h.id} // tp=0x${h.id.toString(16)}`;
    if (dom.hiTask) {
      dom.hiTask.textContent =
        h.tid > 0 && h.task !== 'WFI_IDLE' ? `${h.task} [TID ${h.tid}]` : 'WFI_IDLE';
    }
    if (dom.hiPriv) {
      const modeStr = h.user === 1 ? 'U-MODE' : 'S-MODE';
      dom.hiPriv.textContent = `${modeStr} (noff=${h.noff})`;
    }
    if (dom.hiTicks) dom.hiTicks.textContent = fmtNum(h.ticks);
    if (dom.hiSwSteal) dom.hiSwSteal.textContent = `${fmtNum(h.sw)} / ${fmtNum(h.steals)}`;
    if (dom.hiRcu) dom.hiRcu.textContent = `${h.rcu_depth} / GP#${h.rcu_qs}`;

    if (dom.hiDequeSlots) {
      const tids = Array.isArray(h.rq_tids) ? h.rq_tids : [];
      if (h.rq === 0 && tids.length === 0) {
        dom.hiDequeSlots.innerHTML = '<span class="dq-empty">EMPTY [WFI]</span>';
      } else {
        const chips = [];
        const totalShown = tids.length;
        tids.forEach((tid, idx) => {
          const isHead = idx === 0;
          const isTail = idx === totalShown - 1 && h.rq <= totalShown;
          const cls = ['dq-chip'];
          if (isHead) cls.push('head');
          if (isTail) cls.push('tail');
          const prefix = isHead ? 'HEAD ' : isTail ? 'TAIL ' : '';
          chips.push(`<span class="${cls.join(' ')}">${prefix}T${tid}</span>`);
        });
        if (h.rq > totalShown) {
          chips.push(`<span class="dq-chip tail">+${h.rq - totalShown} TAIL</span>`);
        }
        dom.hiDequeSlots.innerHTML = chips.join('');
      }
    }
  }

  /* =========================================================================
   * Tab 01: Work-Stealing Deques, swtch.S Stepper & Task Table
   * ========================================================================= */
  const DEQUE_TRACK_SLOTS = 6;

  function updateSchedLab(telem) {
    if (!dom.liveDequesGrid || !Array.isArray(telem.harts)) return;
    const harts = telem.harts;

    if (state.builtDequeHarts !== harts.length) {
      state.builtDequeHarts = harts.length;
      dom.liveDequesGrid.innerHTML = harts
        .map(
          (h) => `
          <div class="hart-dq-row" data-hart="${h.id}">
            <div class="hdq-label">HART-${h.id}</div>
            <div class="hdq-track">
              ${Array.from(
                { length: DEQUE_TRACK_SLOTS },
                (_, s) => `<div class="hdq-slot" data-slot="${s}">·</div>`
              ).join('')}
            </div>
            <div class="hdq-meta">RQ:0 | ST:0</div>
          </div>`
        )
        .join('');
    }

    const rows = dom.liveDequesGrid.children;
    for (let i = 0; i < harts.length && i < rows.length; i++) {
      const h = harts[i];
      const row = rows[i];
      row.classList.toggle('selected', h.id === state.selectedHart);

      const lbl = row.querySelector('.hdq-label');
      if (lbl) {
        const tag = h.user === 1 ? 'U' : h.task !== 'WFI_IDLE' ? 'S' : 'WFI';
        lbl.textContent = `H${h.id} [${tag}]`;
      }

      const slots = row.querySelectorAll('.hdq-slot');
      const tids = Array.isArray(h.rq_tids) ? h.rq_tids : [];
      const occCount = Math.min(DEQUE_TRACK_SLOTS, h.rq);

      for (let s = 0; s < slots.length; s++) {
        const slotEl = slots[s];
        const occupied = s < occCount;
        const isHead = occupied && s === 0;
        const isTail = occupied && s === occCount - 1;
        slotEl.className = 'hdq-slot';
        if (occupied) slotEl.classList.add('occupied');
        if (isHead) slotEl.classList.add('head-slot');
        if (isTail) slotEl.classList.add('tail-slot');

        if (!occupied) {
          slotEl.textContent = '·';
        } else if (s === DEQUE_TRACK_SLOTS - 1 && h.rq > DEQUE_TRACK_SLOTS) {
          slotEl.textContent = `+${h.rq - (DEQUE_TRACK_SLOTS - 1)}`;
        } else if (tids[s] !== undefined) {
          slotEl.textContent = `T${tids[s]}`;
        } else {
          slotEl.textContent = 'RUN';
        }
      }

      const meta = row.querySelector('.hdq-meta');
      if (meta) {
        meta.textContent = `RQ:${h.rq} | ST:${h.steals}`;
      }
    }

    // If @TASKS hasn't arrived yet, synthesize live rows from harts
    if (state.latestTasks.length === 0) {
      const synthTasks = harts
        .filter((h) => h.tid > 0 && h.task !== 'WFI_IDLE')
        .map((h) => ({
          tid: h.tid,
          name: h.task,
          state: 'RUNNING',
          hart: h.id,
          user: h.user,
          runs: h.sw,
          stolen: h.steals,
        }));
      renderTasksTable(synthTasks);
    }
  }

  function handleTasks(tasks) {
    if (!Array.isArray(tasks)) return;
    state.latestTasks = tasks;
    renderTasksTable(tasks);
  }

  function renderTasksTable(tasks) {
    if (!dom.tasksTableBody) return;
    const sorted = [...tasks].sort((a, b) => (a.tid || 0) - (b.tid || 0));
    if (sorted.length === 0) {
      dom.tasksTableBody.innerHTML =
        '<tr><td colspan="7" class="mono-dim">ALL HARTS IN WFI_IDLE</td></tr>';
      return;
    }

    dom.tasksTableBody.innerHTML = sorted
      .map((t) => {
        const modeCls = t.user ? 'user' : 'kern';
        const modeTxt = t.user ? 'U-MODE' : 'S-MODE';
        const rawState = String(t.state || 'RUNNABLE').toUpperCase();
        let stCls = 'runnable';
        if (rawState === 'RUNNING') stCls = 'running';
        else if (rawState === 'SLEEPING') stCls = 'sleeping';
        else if (rawState === 'ZOMBIE') stCls = 'zombie';

        return `<tr>
          <td>#${escHtml(t.tid)}</td>
          <td><code>${escHtml(t.name)}</code></td>
          <td><span class="badge-mode ${modeCls}">${modeTxt}</span></td>
          <td><span class="badge-state ${stCls}">${escHtml(rawState)}</span></td>
          <td>H${escHtml(t.hart >= 0 ? t.hart : 0)}</td>
          <td>${fmtNum(t.runs || 0)}</td>
          <td>${fmtNum(t.stolen || 0)}</td>
        </tr>`;
      })
      .join('');
  }

  function stepSwtchPipeline() {
    state.swtchStep = (state.swtchStep + 1) % 4;
    if (dom.swtchPipeline) {
      dom.swtchPipeline.querySelectorAll('.sp-step').forEach((el) => {
        el.classList.toggle('active', Number(el.dataset.step) === state.swtchStep);
      });
    }
    if (dom.swtchExplain) {
      dom.swtchExplain.textContent = SWTCH_COMMENTARY[state.swtchStep];
    }
    synth.click();
  }

  /* =========================================================================
   * Tab 02: Sv39 39-Bit Page Table Decoder & CoW State Machine
   * ========================================================================= */
  function parseVaBigInt(raw) {
    const clean = String(raw || '').trim().replace(/_/g, '');
    if (!clean) return null;
    try {
      const val = clean.startsWith('0x') || clean.startsWith('0X')
        ? BigInt(clean)
        : /^[0-9a-fA-F]+$/.test(clean) && /[a-fA-F]/.test(clean)
          ? BigInt(`0x${clean}`)
          : BigInt(clean);
      if (val < 0n || val > 0xffffffffffffffffn) return null;
      return val;
    } catch (_err) {
      return null;
    }
  }

  function classifyKernelVa(va, isCanonical, bit38) {
    if (!isCanonical) {
      return {
        region: 'NON-CANONICAL SV39 FAULT',
        perms: 'HARDWARE PAGE FAULT (scause = 12 / 13 / 15)',
        pa: 'ABORT BEFORE L2 WALK',
        detail:
          'RISC-V Sv39 requires bits [63:39] to identically replicate bit 38. Hardware traps into stvec immediately without walking satp.',
      };
    }
    if (bit38 === 1n) {
      return {
        region: 'HIGH-HALF CANONICAL SV39 (UNMAPPED)',
        perms: 'L2 PTE_V = 0 (MAXVA = 0x4000000000)',
        pa: 'UNMAPPED',
        detail:
          'Canonical negative Sv39 VA, but riscv-smp-kernel uses lower-half MAXVA (256 GiB) topped by TRAMPOLINE at 0x3ffffff000.',
      };
    }

    const pageBase = va & ~0xfffn;
    const off = va & 0xfffn;

    if (pageBase === 0x3ffffff000n) {
      return {
        region: 'TRAMPOLINE (trampoline.S: uservec / userret)',
        perms: 'PTE_V | PTE_R | PTE_X  [S-Mode Shared Top Page]',
        pa: `0x80001${off.toString(16).padStart(3, '0')} (Kernel .text trampoline)`,
        detail:
          'Mapped at identical VA (MAXVA - 4 KiB) in BOTH kernel_pagetable and every user pagetable so sscratch/satp swap executes seamlessly.',
      };
    }
    if (pageBase === 0x3fffffe000n) {
      return {
        region: 'TRAPFRAME (struct user_trapframe)',
        perms: 'PTE_V | PTE_R | PTE_W  [Per-Process S-Mode Save Frame]',
        pa: `Per-task Buddy Page + 0x${off.toString(16).padStart(3, '0')}`,
        detail:
          'Holds saved user x1..x31, epc, kernel_satp, kernel_sp, kernel_trap, and hartid at TRAMPOLINE - 4 KiB.',
      };
    }
    if (va >= 0x80000000n && va < 0x80020000n) {
      return {
        region: 'KERNBASE .text / .rodata (Direct-Mapped Kernel Image)',
        perms: 'PTE_V | PTE_R | PTE_X',
        pa: `0x${va.toString(16).padStart(8, '0')} (Identity VA == PA)`,
        detail:
          'Freestanding RV64GC kernel instructions & read-only constants protected without PTE_W or PTE_U.',
      };
    }
    if (va >= 0x80020000n && va < 0x88000000n) {
      return {
        region: 'KERNBASE .data / Binary Buddy PMM DRAM (128 MiB)',
        perms: 'PTE_V | PTE_R | PTE_W',
        pa: `0x${va.toString(16).padStart(8, '0')} (Identity VA == PA)`,
        detail:
          'Direct-mapped physical RAM up to PHYSTOP (0x88000000): backs kernel data, 16 KiB task kstacks, page tables, and slab magazines.',
      };
    }
    if (va >= 0x10001000n && va < 0x10002000n) {
      return {
        region: 'VIRTIO0 MMIO Block Device (PLIC IRQ 1)',
        perms: 'PTE_V | PTE_R | PTE_W  [Uncached Device MMIO]',
        pa: `0x${va.toString(16).padStart(8, '0')}`,
        detail:
          'VirtIO-MMIO v2 split-virtqueue registers driving chained 3-descriptor 512-byte sector DMA.',
      };
    }
    if (va >= 0x10000000n && va < 0x10001000n) {
      return {
        region: 'UART0 NS16550A Serial Controller (PLIC IRQ 10)',
        perms: 'PTE_V | PTE_R | PTE_W  [Uncached Device MMIO]',
        pa: `0x${va.toString(16).padStart(8, '0')}`,
        detail:
          'Bidirectional console & atomic @TELEM / @TASKS / @EVENT JSON stream register window.',
      };
    }
    if (va >= 0x0c000000n && va < 0x0c400000n) {
      return {
        region: 'PLIC Platform-Level Interrupt Controller',
        perms: 'PTE_V | PTE_R | PTE_W  [MMIO 0x0c000000]',
        pa: `0x${va.toString(16).padStart(8, '0')}`,
        detail:
          'Routes external UART0 (IRQ 10) and VirtIO0 (IRQ 1) interrupts to per-hart S-mode contexts via Claim/Complete.',
      };
    }
    if (va >= 0x02000000n && va < 0x02010000n) {
      return {
        region: 'CLINT Core-Local Interruptor (MSIP & MTIMECMP)',
        perms: 'PTE_V | PTE_R | PTE_W  [MMIO 0x02000000]',
        pa: `0x${va.toString(16).padStart(8, '0')}`,
        detail:
          'Triggers cross-hart software IPIs (MSIP -> mtrapvec -> SSIP -> sfence.vma) and 100 Hz preemption timer ticks.',
      };
    }
    if (va >= 0x00100000n && va < 0x00101000n) {
      return {
        region: 'QEMU_TEST_FINISHER (SiFive Test MMIO)',
        perms: 'PTE_V | PTE_R | PTE_W',
        pa: `0x${va.toString(16).padStart(8, '0')}`,
        detail: ' Clean hardware poweroff/exit register (0x5555 PASS / 0x3333 FAIL).',
      };
    }
    if (va < 0x00100000n) {
      return {
        region: 'User Process Virtual Segment (.text / stack / heap)',
        perms: 'PTE_V | PTE_U | PTE_R | PTE_W | PTE_X  (or PTE_U | PTE_R | PTE_COW)',
        pa: `Dynamic PMM Frame + 0x${off.toString(16).padStart(3, '0')}`,
        detail:
          'User-accessible U-mode pages. On SYS_fork(), uvm_copy_cow() clears PTE_W and sets PTE_COW (bit 8) to trap store scause=15.',
      };
    }

    return {
      region: 'Unmapped Virtual Address Hole (Guard Region)',
      perms: 'PTE_V = 0  [Translation Fault]',
      pa: 'NONE (stval = VA)',
      detail:
        'Canonical 39-bit Sv39 VA with no valid leaf PTE in kernel_pagetable — dereference raises S/U Page Fault.',
    };
  }

  function renderSv39Decoder() {
    if (!dom.vaInput || !dom.sv39Breakdown) return;
    const va = parseVaBigInt(dom.vaInput.value);

    if (va === null) {
      dom.sv39Breakdown.innerHTML = `
        <div class="sv39-walk-card">
          <strong>INVALID 64-BIT HEX/INT VIRTUAL ADDRESS</strong>
          <div>Enter a valid RV64 hex address such as <code>0x3ffffff000</code> or <code>0x80000000</code>.</div>
        </div>`;
      return;
    }

    const signBits = (va >> 39n) & 0x1ffffffn;
    const bit38 = (va >> 38n) & 1n;
    const isCanonical =
      (bit38 === 0n && signBits === 0n) || (bit38 === 1n && signBits === 0x1ffffffn);

    const vpn2 = Number((va >> 30n) & 0x1ffn);
    const vpn1 = Number((va >> 21n) & 0x1ffn);
    const vpn0 = Number((va >> 12n) & 0x1ffn);
    const off = Number(va & 0xfffn);

    const signHex = `0x${signBits.toString(16).padStart(7, '0')}`;
    const signStatus = isCanonical ? (bit38 === 0n ? '0..0 OK' : '1..1 OK') : 'NON-CANON!';

    const info = classifyKernelVa(va, isCanonical, bit38);

    dom.sv39Breakdown.innerHTML = `
      <div class="sv39-bits-row">
        <div class="sv39-seg sign">
          <div class="sv39-seg-name">SIGN [63:39]</div>
          <div class="sv39-seg-val">${signHex}</div>
          <div class="sv39-seg-bits">${signStatus}</div>
        </div>
        <div class="sv39-seg vpn2">
          <div class="sv39-seg-name">VPN[2] [38:30]</div>
          <div class="sv39-seg-val">#${vpn2} (0x${vpn2.toString(16)})</div>
          <div class="sv39-seg-bits">${vpn2.toString(2).padStart(9, '0')}</div>
        </div>
        <div class="sv39-seg vpn1">
          <div class="sv39-seg-name">VPN[1] [29:21]</div>
          <div class="sv39-seg-val">#${vpn1} (0x${vpn1.toString(16)})</div>
          <div class="sv39-seg-bits">${vpn1.toString(2).padStart(9, '0')}</div>
        </div>
        <div class="sv39-seg vpn0">
          <div class="sv39-seg-name">VPN[0] [20:12]</div>
          <div class="sv39-seg-val">#${vpn0} (0x${vpn0.toString(16)})</div>
          <div class="sv39-seg-bits">${vpn0.toString(2).padStart(9, '0')}</div>
        </div>
        <div class="sv39-seg off">
          <div class="sv39-seg-name">OFFSET [11:0]</div>
          <div class="sv39-seg-val">0x${off.toString(16).padStart(3, '0')}</div>
          <div class="sv39-seg-bits">${off.toString(2).padStart(12, '0')}</div>
        </div>
      </div>
      <div class="sv39-walk-card">
        <div><strong>${escHtml(info.region)}</strong></div>
        <div>PTE FLAGS: <code>${escHtml(info.perms)}</code> &nbsp;|&nbsp; TARGET PA: <code>${escHtml(info.pa)}</code></div>
        <div>WALK: <code>L2[${vpn2}] -&gt; L1[${vpn1}] -&gt; L0[${vpn0}] + 0x${off.toString(16).padStart(3, '0')}</code> — ${escHtml(info.detail)}</div>
      </div>
    `;
  }

  function setCowStep(step) {
    state.cowStep = ((step % 4) + 4) % 4;
    if (dom.cowStages) {
      dom.cowStages.querySelectorAll('.cow-stage').forEach((el) => {
        el.classList.toggle('active', Number(el.dataset.cstep) === state.cowStep);
      });
    }
  }

  function autoAnimateCowPipeline() {
    if (state.cowAnimTimer) window.clearInterval(state.cowAnimTimer);
    let idx = 0;
    setCowStep(0);
    state.cowAnimTimer = window.setInterval(() => {
      idx += 1;
      if (idx <= 3) {
        setCowStep(idx);
      } else {
        window.clearInterval(state.cowAnimTimer);
        state.cowAnimTimer = null;
      }
    }, 240);
  }

  function updateVmLabStats(telem) {
    if (dom.vmCowTotal) dom.vmCowTotal.textContent = fmtNum(telem.cow_faults || 0);
    if (dom.vmShootdownReadout) {
      dom.vmShootdownReadout.textContent = `SHOOTDOWNS: ${fmtNum(
        telem.tlb_shootdowns || 0
      )} | RESCHED IPIs: ${fmtNum(telem.resched_ipis || 0)}`;
    }
  }

  /* =========================================================================
   * Tab 03: Ticket vs. 64B MCS Spinlock Bars & Epoch RCU Matrix
   * ========================================================================= */
  function updateLockwarBars(ev) {
    const tCyc = Math.max(1, Number(ev.ticket_cyc) || 1);
    const mCyc = Math.max(1, Number(ev.mcs_cyc) || 1);
    const ops = Math.max(1, Number(ev.ops) || 20000);
    const harts = Number(ev.harts) || state.currentSmp;
    const maxCyc = Math.max(tCyc, mCyc);
    const ratio = (tCyc / mCyc).toFixed(2);

    if (dom.barTicket) {
      dom.barTicket.style.width = `${Math.max(10, (tCyc / maxCyc) * 100).toFixed(1)}%`;
    }
    if (dom.barMcs) {
      dom.barMcs.style.width = `${Math.max(10, (mCyc / maxCyc) * 100).toFixed(1)}%`;
    }
    if (dom.lblTicketCyc) {
      dom.lblTicketCyc.textContent = `${fmtNum(tCyc)} RV64 cycles (${Math.round(
        tCyc / ops
      )} cyc/op across ${harts} harts)`;
    }
    if (dom.lblMcsCyc) {
      dom.lblMcsCyc.textContent = `${fmtNum(mCyc)} RV64 cycles (${Math.round(
        mCyc / ops
      )} cyc/op — ${ratio}× FASTER local handoff)`;
    }
  }

  function updateSyncRcuLab(telem) {
    const rcu = telem.rcu || {};
    const harts = Array.isArray(telem.harts) ? telem.harts : [];

    if (dom.rcuGpDone) dom.rcuGpDone.textContent = fmtNum(rcu.gp || 0);
    if (dom.rcuGpReq) dom.rcuGpReq.textContent = fmtNum(rcu.req_gp || 0);
    if (dom.rcuGpState) {
      if (rcu.active) {
        dom.rcuGpState.textContent = `GP#${rcu.req_gp} ACTIVE (QS 0x${(rcu.qs_mask || 0).toString(
          16
        )}/0x${(rcu.target_mask || 0).toString(16)})`;
      } else if (rcu.pending_mask) {
        dom.rcuGpState.textContent = `CB DRAIN (0x${rcu.pending_mask.toString(16)})`;
      } else {
        dom.rcuGpState.textContent = 'IDLE // QUIESCENT';
      }
    }

    if (!dom.rcuHartMatrix) return;

    if (state.builtRcuHarts !== harts.length) {
      state.builtRcuHarts = harts.length;
      dom.rcuHartMatrix.innerHTML = harts
        .map(
          (h) => `
          <div class="rcu-cell quiescent" data-hart="${h.id}">
            <div class="rcu-cell-title">HART-${h.id}</div>
            <div class="rcu-cell-val">QS GP#0</div>
          </div>`
        )
        .join('');
    }

    const cells = dom.rcuHartMatrix.children;
    for (let i = 0; i < harts.length && i < cells.length; i++) {
      const h = harts[i];
      const cell = cells[i];
      const bit = 1 << h.id;
      const inTarget = ((rcu.target_mask || 0) & bit) !== 0;
      const seenQs = ((rcu.qs_mask || 0) & bit) !== 0;
      const hasCb = ((rcu.pending_mask || 0) & bit) !== 0;

      let statusCls = 'quiescent';
      let valTxt = `QS GP#${h.rcu_qs}`;

      if (h.rcu_depth > 0) {
        statusCls = 'reading';
        valTxt = `READER (d=${h.rcu_depth})`;
      } else if ((rcu.active && inTarget && !seenQs) || hasCb) {
        statusCls = 'pending';
        valTxt = rcu.active && !seenQs ? 'AWAIT QS' : `CB Q • GP#${h.rcu_qs}`;
      }

      cell.className = `rcu-cell ${statusCls}`;
      const valEl = cell.querySelector('.rcu-cell-val');
      if (valEl) valEl.textContent = valTxt;
    }
  }

  /* =========================================================================
   * Tab 04: 11-Order Binary Buddy Pyramid & Lockless Slab Magazine Heatmap
   * ========================================================================= */
  function updateBuddyXorSample(order) {
    const ord = Math.max(0, Math.min(10, Number(order) || 0));
    state.selectedBuddyOrder = ord;
    if (dom.buddyCalcSample) {
      const basePa = 0x80200000;
      const buddyPa = (basePa ^ (4096 << ord)) >>> 0;
      dom.buddyCalcSample.textContent = `PA 0x${basePa
        .toString(16)
        .padStart(8, '0')} (Ord ${ord}: ${BUDDY_LABELS[ord]}) <-> Buddy 0x${buddyPa
        .toString(16)
        .padStart(8, '0')}`;
    }
    if (dom.buddyPyramid) {
      dom.buddyPyramid.querySelectorAll('.buddy-row').forEach((row) => {
        row.classList.toggle('selected', Number(row.dataset.order) === ord);
      });
    }
  }

  function updateMemoryLab(telem) {
    const pmm = telem.pmm || { total: 0, free: 0, orders: [] };
    const kalloc = telem.kalloc || { hits: 0, refills: 0, active: 0, mags: [] };

    if (dom.pmmFreeSummary) {
      const mib = ((pmm.free * 4) / 1024).toFixed(1);
      dom.pmmFreeSummary.textContent = `FREE: ${fmtNum(pmm.free)} / ${fmtNum(
        pmm.total
      )} PAGES (${mib} MiB)`;
    }

    if (dom.buddyPyramid) {
      if (!state.builtBuddyRows) {
        state.builtBuddyRows = true;
        dom.buddyPyramid.innerHTML = Array.from(
          { length: 11 },
          (_, o) => `
          <div class="buddy-row ${o === state.selectedBuddyOrder ? 'selected' : ''}" data-order="${o}" style="cursor:pointer">
            <div class="buddy-ord">Ord ${o} (${BUDDY_LABELS[o]})</div>
            <div class="buddy-bar-track"><div class="buddy-bar-fill" style="width:0%"></div></div>
            <div class="buddy-cnt">0 blk</div>
          </div>`
        ).join('');
      }

      const orders = Array.isArray(pmm.orders) ? pmm.orders : [];
      // Compute smooth visual scale using log2(pages + 1) so both Order 0..6 and Order 10 bars read clearly
      let maxScore = 1;
      const scores = [];
      for (let o = 0; o <= 10; o++) {
        const cnt = orders[o] || 0;
        const pages = cnt * (1 << o);
        const sc = cnt > 0 ? Math.log2(pages + 2) : 0;
        scores.push(sc);
        if (sc > maxScore) maxScore = sc;
      }

      const rows = dom.buddyPyramid.children;
      for (let o = 0; o <= 10 && o < rows.length; o++) {
        const cnt = orders[o] || 0;
        const row = rows[o];
        row.classList.toggle('selected', o === state.selectedBuddyOrder);
        const fill = row.querySelector('.buddy-bar-fill');
        const cntEl = row.querySelector('.buddy-cnt');
        const pct = cnt > 0 ? Math.max(6, (scores[o] / maxScore) * 100) : 0;
        if (fill) fill.style.width = `${pct.toFixed(1)}%`;
        if (cntEl) cntEl.textContent = `${cnt} blk (${fmtNum(cnt * (1 << o))}p)`;
      }
    }

    // Per-Hart Slab Magazines
    const hits = kalloc.hits || 0;
    const refills = kalloc.refills || 0;
    const totalOps = hits + refills;
    const hitPct = totalOps > 0 ? ((hits / totalOps) * 100).toFixed(1) : '100.0';

    if (dom.kallocHitRate) dom.kallocHitRate.textContent = `FAST-PATH HIT RATE: ${hitPct}%`;
    if (dom.kaHits) dom.kaHits.textContent = fmtNum(hits);
    if (dom.kaRefills) dom.kaRefills.textContent = fmtNum(refills);
    if (dom.kaActive) dom.kaActive.textContent = fmtNum(kalloc.active || 0);

    if (dom.magHeatmap) {
      const mags = Array.isArray(kalloc.mags) ? kalloc.mags : [];
      const hCount = mags.length || state.currentSmp;

      if (state.builtMagHarts !== hCount) {
        state.builtMagHarts = hCount;
        const hdrCells = [
          '<div class="mag-hdr">HART</div>',
          ...MAG_CLASS_LABELS.map((lbl) => `<div class="mag-hdr">${lbl}</div>`),
        ].join('');

        const bodyRows = Array.from({ length: hCount }, (_, h) => {
          const cells = MAG_CLASS_LABELS.map(
            (__, c) => `<div class="mag-cell" data-h="${h}" data-c="${c}">0</div>`
          ).join('');
          return `<div class="mag-hdr">H${h}</div>${cells}`;
        }).join('');

        dom.magHeatmap.innerHTML = `<div class="mag-grid" style="grid-template-columns: 48px repeat(8, minmax(0, 1fr));">${hdrCells}${bodyRows}</div>`;
      }

      const grid = dom.magHeatmap.querySelector('.mag-grid');
      if (grid) {
        const cells = grid.querySelectorAll('.mag-cell');
        cells.forEach((cell) => {
          const h = Number(cell.dataset.h);
          const c = Number(cell.dataset.c);
          const count = (mags[h] && mags[h][c]) || 0;
          cell.textContent = String(count);
          const ratio = Math.min(1, count / 28);
          if (count === 0) {
            cell.style.backgroundColor = 'rgba(15, 23, 42, 0.45)';
            cell.style.color = '#64748b';
          } else {
            const alpha = (0.14 + ratio * 0.48).toFixed(2);
            cell.style.backgroundColor = `rgba(16, 185, 129, ${alpha})`;
            cell.style.color = ratio > 0.45 ? '#ecfdf5' : '#a7f3d0';
          }
        });
      }
    }
  }

  /* =========================================================================
   * Tab 05: VirtIO-MMIO Split Virtqueue & 16-Byte/Row Hex + ASCII Inspector
   * ========================================================================= */
  function updateVirtioLab(telem) {
    const v = telem.virtio || {};
    if (dom.vioReads) dom.vioReads.textContent = fmtNum(v.reads || 0);
    if (dom.vioWrites) dom.vioWrites.textContent = fmtNum(v.writes || 0);
    if (dom.vioIrqs) dom.vioIrqs.textContent = fmtNum(v.irqs || 0);
    if (dom.vioSector) dom.vioSector.textContent = fmtNum(v.last_sector || 0);
    if (v.inflight) pulseVirtioChain();
  }

  function pulseVirtioChain() {
    if (!dom.virtioChain) return;
    dom.virtioChain.classList.add('pulsing');
    if (state.virtioPulseTimer) window.clearTimeout(state.virtioPulseTimer);
    state.virtioPulseTimer = window.setTimeout(() => {
      if (dom.virtioChain) dom.virtioChain.classList.remove('pulsing');
    }, 950);
  }

  function formatHexDump(hexStr, ev) {
    const clean = String(hexStr || '').replace(/[^0-9a-fA-F]/g, '');
    const bytes = [];
    for (let i = 0; i + 1 < clean.length; i += 2) {
      bytes.push(parseInt(clean.slice(i, i + 2), 16));
    }

    const header = `[SECTOR #${ev.sector} (LBA 0x${Number(ev.sector || 0)
      .toString(16)
      .padStart(4, '0')}) // 512B READBACK ${
      ev.verified ? 'VERIFIED OK' : 'MISMATCH'
    } // PLIC IRQ-1 #${ev.irqs} // ${fmtNum(ev.cycles)} CYC]`;
    const ruler =
      'OFFSET  00 01 02 03 04 05 06 07  08 09 0A 0B 0C 0D 0E 0F  |ASCII           |';

    const rows = [header, ruler];
    const totalRows = Math.max(1, Math.ceil(bytes.length / 16));

    for (let r = 0; r < totalRows; r++) {
      const base = r * 16;
      const leftHex = [];
      const rightHex = [];
      let ascii = '';

      for (let c = 0; c < 16; c++) {
        const idx = base + c;
        if (idx < bytes.length) {
          const b = bytes[idx];
          const hx = b.toString(16).toUpperCase().padStart(2, '0');
          if (c < 8) leftHex.push(hx);
          else rightHex.push(hx);
          ascii += b >= 0x20 && b <= 0x7e ? String.fromCharCode(b) : '.';
        } else {
          if (c < 8) leftHex.push('--');
          else rightHex.push('--');
          ascii += ' ';
        }
      }

      const offStr = `0x${base.toString(16).toUpperCase().padStart(4, '0')}`;
      rows.push(`${offStr}  ${leftHex.join(' ')}  ${rightHex.join(' ')}  |${ascii}|`);
    }

    if (bytes.length < 512) {
      rows.push(
        `... [512-byte DMA frame sealed & memcmp()-verified; ${bytes.length}B header wire-captured]`
      );
    }
    return rows.join('\n');
  }

  /* =========================================================================
   * @EVENT Hardware Audit Feed & Directive Completion Wiring
   * ========================================================================= */
  function describeHwEvent(ev) {
    switch (ev.type) {
      case 'steal':
        return {
          title: 'DIR-01 // WORK-STEALING SWARM',
          metric: `+${fmtNum(ev.steals_delta)} STEALS // +${fmtNum(ev.sw_delta)} CTX_SW (${fmtShortCycles(ev.cycles)})`,
          detail: `Spawned <strong>${ev.workers}</strong> drones on HART-0 -> <code>+${fmtNum(
            ev.steals_delta
          )}</code> tail steals, <code>+${fmtNum(ev.sw_delta)}</code> switches in <code>${fmtShortCycles(
            ev.cycles
          )}</code>.`,
        };
      case 'lockwar': {
        const speedup = (Number(ev.ticket_cyc) / Math.max(1, Number(ev.mcs_cyc))).toFixed(2);
        return {
          title: 'DIR-02 // TICKET vs. 64B MCS',
          metric: `MCS ${speedup}× FASTER (${fmtShortCycles(ev.mcs_cyc)} vs ${fmtShortCycles(ev.ticket_cyc)})`,
          detail: `<code>${fmtNum(ev.ops)}</code> critical sections (${ev.harts}H): Ticket <code>${fmtShortCycles(
            ev.ticket_cyc
          )}</code> vs MCS <code>${fmtShortCycles(ev.mcs_cyc)}</code> (<strong>${speedup}×</strong>).`,
        };
      }
      case 'rcu':
        return {
          title: 'DIR-03 // EPOCH RCU PURGE',
          metric: `GP #${ev.gp_start}->#${ev.gp_end} // ${fmtNum(ev.reads)} LOCKLESS READS`,
          detail: `Advanced GP <code>#${ev.gp_start} -&gt; #${ev.gp_end}</code> across <strong>${fmtNum(
            ev.reads
          )}</strong> zero-atomic reads (sync=<code>${ev.sync_reclaimed}</code>, call_rcu=<code>${
            ev.async_reclaimed
          }</code>).`,
        };
      case 'tlb':
        return {
          title: 'DIR-04 // TLB SHOOTDOWN BLITZ',
          metric: `+${fmtNum(ev.shootdowns_delta)} SFENCE.VMA IPIs (${fmtShortCycles(ev.cycles)})`,
          detail: `CLINT MSIP -> SSIP delivered <strong>+${fmtNum(
            ev.shootdowns_delta
          )}</strong> remote <code>sfence.vma</code> shootdowns @ <code>${escHtml(
            ev.sample_va || '0x80024000'
          )}</code> (${fmtShortCycles(ev.cycles)}).`,
        };
      case 'cow':
        return {
          title: 'DIR-05 // U-MODE CoW FAULT',
          metric: `${ev.clones} CLONES // +${ev.cow_delta} CoW SPLITS (TOT ${ev.total_cow})`,
          detail: `Launched <strong>${ev.clones}</strong> U-mode clones; trapped <code>+${
            ev.cow_delta
          }</code> <code>scause=15</code> store faults &amp; split 4 KiB frames (${fmtShortCycles(
            ev.cycles
          )}).`,
        };
      case 'matmul': {
        const sp = (Number(ev.seq_cyc) / Math.max(1, Number(ev.par_cyc))).toFixed(2);
        return {
          title: 'DIR-06 // FORK-JOIN MATMUL',
          metric: `${ev.dim}×${ev.dim} ${sp}× SPEEDUP // ${ev.verified ? 'VERIFIED' : 'ERR'}`,
          detail: `${ev.dim}×${ev.dim} INT64: 1-hart <code>${fmtShortCycles(
            ev.seq_cyc
          )}</code> vs SMP <code>${fmtShortCycles(ev.par_cyc)}</code> (<strong>${sp}×</strong>, CRC <code>${escHtml(
            String(ev.checksum || '').slice(0, 10)
          )}</code>).`,
        };
      }
      case 'buddy':
        return {
          title: 'DIR-07 // BUDDY & SLAB SURGE',
          metric: `${ev.alloc_pages} PG CARVED & COALESCED // LEAK=${ev.leaked}`,
          detail: `Carved &amp; XOR-coalesced <strong>${ev.alloc_pages}</strong> pages (leak=<code>${
            ev.leaked
          }</code>), magazine fast hits <code>+${ev.hits_delta}</code> (${fmtShortCycles(ev.cycles)}).`,
        };
      case 'disk':
        return {
          title: 'DIR-08 // VIRTIO-MMIO DMA SEAL',
          metric: `SECTOR #${ev.sector} SEALED // IRQ=${ev.irqs} // ${ev.verified ? 'VERIFIED' : 'ERR'}`,
          detail: `3-descriptor DMA write+readback on sector <code>#${ev.sector}</code> ${
            ev.verified ? '<strong>VERIFIED</strong>' : 'FAILED'
          } (PLIC IRQ-1=<code>${ev.irqs}</code>, ${fmtShortCycles(ev.cycles)}).`,
        };
      default:
        return {
          title: `EVENT // ${String(ev.type || 'KERNEL').toUpperCase()}`,
          metric: 'COMPLETED',
          detail: `<code>${escHtml(JSON.stringify(ev))}</code>`,
        };
    }
  }

  function handleHwEvent(ev, isHistorical = false) {
    if (!ev || !ev.type) return;
    const info = describeHwEvent(ev);

    // Clear directive running spinner & mark completed
    const timerId = state.runningDirectives.get(ev.type);
    if (timerId) {
      window.clearTimeout(timerId);
      state.runningDirectives.delete(ev.type);
    }
    const card = dom.directiveList
      ? dom.directiveList.querySelector(`.directive-card[data-cmd="${ev.type}"]`)
      : null;
    if (card) {
      card.classList.remove('running');
      card.classList.add('completed');
    }
    const metricEl = $(`metric-${ev.type}`);
    if (metricEl) {
      metricEl.textContent = info.metric;
    }

    // Specialized X-Ray lab updates driven by @EVENT payloads
    if (ev.type === 'lockwar') {
      updateLockwarBars(ev);
    } else if (ev.type === 'disk') {
      pulseVirtioChain();
      if (dom.virtioHexDump && ev.hex) {
        dom.virtioHexDump.textContent = formatHexDump(ev.hex, ev);
      }
    } else if (ev.type === 'cow' && !isHistorical) {
      autoAnimateCowPipeline();
    }

    // Ensure canvas always fires signature particles even if sub-180ms bare-metal directive finished between @TELEM ticks
    if (!isHistorical) {
      triggerSignatureEventParticles(ev);
      synth.complete();
    }

    // Prepend card into #eventFeed
    state.eventCount += 1;
    if (dom.eventCountBadge) {
      dom.eventCountBadge.textContent = `${state.eventCount} EVENT${
        state.eventCount === 1 ? '' : 'S'
      }`;
    }
    if (dom.eventFeed) {
      const empty = dom.eventFeed.querySelector('.event-empty');
      if (empty) empty.remove();

      const item = document.createElement('div');
      item.className = `event-card ev-${ev.type}`;
      item.innerHTML = `
        <div class="ev-head" style="display:flex;justify-content:space-between;align-items:center;gap:8px;margin-bottom:3px;">
          <strong>${escHtml(info.title)}</strong>
          <span class="mono-dim">${escHtml(ev.ts || nowStamp())}</span>
        </div>
        <div class="ev-body">${info.detail}</div>
      `;
      dom.eventFeed.prepend(item);

      while (dom.eventFeed.children.length > 48) {
        dom.eventFeed.lastElementChild.remove();
      }
    }
  }

  function triggerSignatureEventParticles(ev) {
    const now = performance.now();
    const last = state.lastEventBurstMs[ev.type] || 0;
    if (now - last < 240) return;
    state.lastEventBurstMs[ev.type] = now;

    const n = state.currentSmp || 4;
    if (ev.type === 'steal' || ev.type === 'matmul') {
      for (let h = 1; h < n; h++) {
        enqueueParticle({
          kind: 'steal',
          fromHart: 0,
          toHart: h,
          t: -(h - 1) * 0.1,
          speed: 0.024,
          label: ev.type === 'matmul' ? 'PAR_FOR' : '+STEAL',
        });
      }
      synth.steal();
    } else if (ev.type === 'tlb' || ev.type === 'lockwar' || ev.type === 'rcu') {
      const lbl =
        ev.type === 'tlb' ? 'SFENCE.VMA' : ev.type === 'rcu' ? 'SYNC_RCU' : 'MCS HANDOFF';
      for (let h = 0; h < n; h++) {
        enqueueParticle({
          kind: 'ipi',
          toHart: h,
          t: -h * 0.06,
          speed: 0.04,
          label: h === 0 ? lbl : '',
        });
      }
      synth.ipi();
    } else if (ev.type === 'cow') {
      for (let i = 0; i < Math.min(3, n); i++) {
        enqueueParticle({
          kind: 'cow',
          hart: (i + 1) % n,
          t: -i * 0.14,
          speed: 0.024,
          label: 'SCAUSE=15 CoW',
        });
      }
      synth.cow();
    } else if (ev.type === 'disk' || ev.type === 'buddy') {
      enqueueParticle({
        kind: 'dma',
        toHart: 0,
        t: 0,
        speed: 0.032,
        label: ev.type === 'disk' ? 'PLIC IRQ-1 DMA' : 'BUDDY XOR',
      });
      synth.dma();
    }
  }

  function dispatchDirective(cmd, switchTab = true) {
    const card = dom.directiveList
      ? dom.directiveList.querySelector(`.directive-card[data-cmd="${cmd}"]`)
      : null;
    if (card) {
      card.classList.remove('completed');
      card.classList.add('running');
      if (switchTab && card.dataset.tab && document.activeElement !== dom.vaInput) {
        activateXrayTab(card.dataset.tab);
      }
    }

    const metricEl = $(`metric-${cmd}`);
    if (metricEl) {
      metricEl.textContent = 'DISPATCHED // EXECUTING ON HARTS...';
    }

    const prevTimer = state.runningDirectives.get(cmd);
    if (prevTimer) window.clearTimeout(prevTimer);
    const safetyTimer = window.setTimeout(() => {
      state.runningDirectives.delete(cmd);
      if (card) card.classList.remove('running');
    }, 12000);
    state.runningDirectives.set(cmd, safetyTimer);

    synth.dispatch();
    sendCommand(cmd);
  }

  /* =========================================================================
   * NS16550A UART0 Serial Console Log
   * ========================================================================= */
  function appendConsoleLine(entry) {
    if (!dom.uartLog || !entry) return;
    const stickToBottom =
      dom.uartLog.scrollHeight - dom.uartLog.scrollTop - dom.uartLog.clientHeight < 48;

    const row = document.createElement('div');
    const src = entry.source || 'uart';
    row.className = `uart-line src-${src}`;

    const tsSpan = document.createElement('span');
    tsSpan.className = 'mono-dim';
    tsSpan.textContent = `[${entry.ts || nowStamp()}] `;

    const txtSpan = document.createElement('span');
    txtSpan.textContent = String(entry.line || '');
    if (src === 'tx') {
      txtSpan.style.color = COLORS.cyan;
    } else if (src === 'bridge') {
      txtSpan.style.color = COLORS.amber;
    } else if (String(entry.line || '').includes('[overseer]')) {
      txtSpan.style.color = '#a7f3d0';
    }

    row.appendChild(tsSpan);
    row.appendChild(txtSpan);
    dom.uartLog.appendChild(row);

    while (dom.uartLog.children.length > 260) {
      dom.uartLog.firstElementChild.remove();
    }
    if (stickToBottom) {
      dom.uartLog.scrollTop = dom.uartLog.scrollHeight;
    }
  }

  /* =========================================================================
   * High-DPI Canvas Setup (#siliconCanvas & #fluxCanvas)
   * ========================================================================= */
  const siliconView = { ctx: null, w: 900, h: 330, dpr: 1 };
  const fluxView = { ctx: null, w: 360, h: 128, dpr: 1 };

  function resizeCanvases() {
    const dpr = Math.min(window.devicePixelRatio || 1, 2.5);

    if (dom.siliconCanvas) {
      const rect = dom.siliconCanvas.getBoundingClientRect();
      const cssW = Math.max(320, Math.round(rect.width || 900));
      const cssH = Math.max(240, Math.round(rect.height || 330));
      siliconView.w = cssW;
      siliconView.h = cssH;
      siliconView.dpr = dpr;
      dom.siliconCanvas.width = Math.round(cssW * dpr);
      dom.siliconCanvas.height = Math.round(cssH * dpr);
      siliconView.ctx = dom.siliconCanvas.getContext('2d');
    }

    if (dom.fluxCanvas) {
      const rect = dom.fluxCanvas.getBoundingClientRect();
      const cssW = Math.max(220, Math.round(rect.width || 360));
      const cssH = Math.max(96, Math.round(rect.height || 128));
      fluxView.w = cssW;
      fluxView.h = cssH;
      fluxView.dpr = dpr;
      dom.fluxCanvas.width = Math.round(cssW * dpr);
      dom.fluxCanvas.height = Math.round(cssH * dpr);
      fluxView.ctx = dom.fluxCanvas.getContext('2d');
    }
  }

  function computeHartPositions(n, w, h) {
    const cx = w * 0.5;
    const cy = h * 0.49;
    const rx = Math.min(w * 0.37, Math.max(150, w * 0.5 - 92));
    const ry = Math.min(h * 0.33, Math.max(76, h * 0.5 - 56));

    // Symmetric angles avoiding +/-90 deg vertical poles so top/bottom labels & mini deques fit cleanly
    const anglesDeg =
      n <= 4
        ? [-145, -35, 35, 145]
        : [-157.5, -112.5, -67.5, -22.5, 22.5, 67.5, 112.5, 157.5];

    const coords = [];
    for (let i = 0; i < n; i++) {
      const deg = anglesDeg[i % anglesDeg.length];
      const rad = (deg * Math.PI) / 180;
      coords.push({
        id: i,
        x: cx + Math.cos(rad) * rx,
        y: cy + Math.sin(rad) * ry,
        rad,
      });
    }
    return { cx, cy, coords };
  }

  function drawRoundedRect(ctx, x, y, w, h, r) {
    const rr = Math.min(r, w * 0.5, h * 0.5);
    ctx.beginPath();
    ctx.moveTo(x + rr, y);
    ctx.arcTo(x + w, y, x + w, y + h, rr);
    ctx.arcTo(x + w, y + h, x, y + h, rr);
    ctx.arcTo(x, y + h, x, y, rr);
    ctx.arcTo(x, y, x + w, y, rr);
    ctx.closePath();
  }

  function renderSiliconCanvas(nowMs) {
    const { ctx, w, h, dpr } = siliconView;
    if (!ctx) return;

    const tSec = nowMs * 0.001;
    const telem = state.latestTelem;
    const harts =
      telem && Array.isArray(telem.harts) && telem.harts.length > 0
        ? telem.harts
        : twin.harts;
    const n = harts.length;

    ctx.save();
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    // 1. Dark Tactical Silicon Floorplan & Coordinate Grid
    ctx.fillStyle = COLORS.bg;
    ctx.fillRect(0, 0, w, h);

    const step = 28;
    ctx.lineWidth = 1;
    ctx.beginPath();
    for (let x = 0; x <= w; x += step) {
      ctx.moveTo(x + 0.5, 0);
      ctx.lineTo(x + 0.5, h);
    }
    for (let y = 0; y <= h; y += step) {
      ctx.moveTo(0, y + 0.5);
      ctx.lineTo(w, y + 0.5);
    }
    ctx.strokeStyle = COLORS.gridMinor;
    ctx.stroke();

    // Subtle radial silicon die vignette glow
    const { cx, cy, coords } = computeHartPositions(n, w, h);
    const bgGrad = ctx.createRadialGradient(cx, cy, 12, cx, cy, Math.max(w, h) * 0.52);
    bgGrad.addColorStop(0, 'rgba(0, 240, 255, 0.075)');
    bgGrad.addColorStop(0.55, 'rgba(16, 185, 129, 0.02)');
    bgGrad.addColorStop(1, 'rgba(6, 10, 16, 0)');
    ctx.fillStyle = bgGrad;
    ctx.fillRect(0, 0, w, h);

    // Corner floorplan telemetry watermarks
    ctx.font = '10px ui-monospace, SFMono-Regular, Menlo, monospace';
    ctx.fillStyle = 'rgba(148, 163, 184, 0.42)';
    ctx.textAlign = 'left';
    ctx.fillText('DIE::RV64GC-SV39 // DRAM 0x80000000..0x88000000', 12, 16);
    ctx.textAlign = 'right';
    ctx.fillText(`MTTCG COHERENCE FABRIC // ${n} HARTS ONLINE`, w - 12, 16);

    // VirtIO0 MMIO DMA Port anchor on bottom-left edge
    const dmaPort = { x: 48, y: h - 34 };
    ctx.save();
    ctx.strokeStyle = 'rgba(16, 185, 129, 0.35)';
    ctx.setLineDash([3, 4]);
    ctx.beginPath();
    ctx.moveTo(dmaPort.x, dmaPort.y);
    ctx.lineTo(cx - 48, cy + 16);
    ctx.stroke();
    ctx.setLineDash([]);
    drawRoundedRect(ctx, dmaPort.x - 36, dmaPort.y - 11, 78, 20, 4);
    ctx.fillStyle = 'rgba(6, 24, 24, 0.85)';
    ctx.fill();
    ctx.strokeStyle = 'rgba(16, 185, 129, 0.55)';
    ctx.stroke();
    ctx.fillStyle = COLORS.emerald;
    ctx.textAlign = 'center';
    ctx.font = '9.5px ui-monospace, SFMono-Regular, Menlo, monospace';
    ctx.fillText('VIRTIO0 DMA', dmaPort.x + 3, dmaPort.y + 2.5);
    ctx.restore();

    // 2. Interconnect Bus Spokes (Central Nexus <-> Radial Harts)
    coords.forEach((pt, idx) => {
      const hart = harts[idx] || {};
      const active = hart.task && hart.task !== 'WFI_IDLE';
      const isUser = hart.user === 1;

      ctx.beginPath();
      ctx.moveTo(cx, cy);
      ctx.lineTo(pt.x, pt.y);
      ctx.lineWidth = active ? 1.5 : 1;
      ctx.strokeStyle = isUser
        ? 'rgba(255, 42, 109, 0.28)'
        : active
          ? 'rgba(0, 240, 255, 0.24)'
          : 'rgba(100, 116, 139, 0.16)';
      ctx.stroke();

      // Subtle animated coherence carrier dot along active spokes
      if (active) {
        const phase = (tSec * 0.85 + idx * 0.23) % 1;
        const px = cx + (pt.x - cx) * phase;
        const py = cy + (pt.y - cy) * phase;
        ctx.beginPath();
        ctx.arc(px, py, 2, 0, Math.PI * 2);
        ctx.fillStyle = isUser ? COLORS.crimson : COLORS.cyan;
        ctx.fill();
      }
    });

    // 3. Central Rotating COHERENCE & INTERRUPT NEXUS
    const fluxBoost = Math.min(3.2, 1 + (state.rates.ipi + state.rates.sw * 0.05) * 0.02);
    const nexusR = Math.min(46, h * 0.145);

    ctx.save();
    ctx.translate(cx, cy);

    // Outer segmented rotating ring
    ctx.save();
    ctx.rotate(tSec * 0.45 * fluxBoost);
    ctx.strokeStyle = 'rgba(0, 240, 255, 0.48)';
    ctx.lineWidth = 1.6;
    for (let s = 0; s < 4; s++) {
      ctx.beginPath();
      ctx.arc(0, 0, nexusR + 8, s * (Math.PI * 0.5) + 0.14, (s + 1) * (Math.PI * 0.5) - 0.14);
      ctx.stroke();
    }
    ctx.restore();

    // Inner counter-rotating amber/emerald coherence ring
    ctx.save();
    ctx.rotate(-tSec * 0.72 * fluxBoost);
    ctx.strokeStyle =
      telem && telem.rcu && telem.rcu.active
        ? 'rgba(16, 185, 129, 0.75)'
        : 'rgba(255, 176, 32, 0.42)';
    ctx.lineWidth = 1.4;
    ctx.setLineDash([5, 5]);
    ctx.beginPath();
    ctx.arc(0, 0, nexusR + 2, 0, Math.PI * 2);
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.restore();

    // Core disk
    const coreGrad = ctx.createRadialGradient(0, 0, 4, 0, 0, nexusR);
    coreGrad.addColorStop(0, 'rgba(12, 28, 42, 0.96)');
    coreGrad.addColorStop(1, 'rgba(7, 13, 22, 0.96)');
    ctx.beginPath();
    ctx.arc(0, 0, nexusR, 0, Math.PI * 2);
    ctx.fillStyle = coreGrad;
    ctx.fill();
    ctx.lineWidth = 1.5;
    ctx.strokeStyle = 'rgba(0, 240, 255, 0.6)';
    ctx.stroke();

    ctx.textAlign = 'center';
    ctx.fillStyle = COLORS.textBright;
    ctx.font = 'bold 9.5px ui-monospace, SFMono-Regular, Menlo, monospace';
    ctx.fillText('COHERENCE NEXUS', 0, -4);
    ctx.fillStyle = COLORS.cyan;
    ctx.font = '8.5px ui-monospace, SFMono-Regular, Menlo, monospace';
    ctx.fillText('CLINT 0x02000000', 0, 7);
    ctx.fillStyle = COLORS.textDim;
    ctx.fillText('PLIC • SV39', 0, 17);
    ctx.restore();

    // 4. Hardware Particles & Arcs (Steal Vectors, IPI Lasers, CoW Shockwaves, VirtIO DMA)
    renderAndStepParticles(ctx, coords, cx, cy, dmaPort);

    // 5. Radial Hart Nodes (HART-0 .. HART-(N-1))
    const nodeR = n <= 4 ? 27 : 23;
    const hitBoxes = [];

    coords.forEach((pt, idx) => {
      const hart = harts[idx] || {
        id: idx,
        task: 'WFI_IDLE',
        tid: 0,
        user: 0,
        rq: 0,
        noff: 0,
        rq_tids: [],
      };
      const isSelected = hart.id === state.selectedHart;
      const isHovered = hart.id === state.hoveredHart;
      const isIdle = !hart.task || hart.task === 'WFI_IDLE' || hart.tid <= 0;
      const isUser = !isIdle && hart.user === 1;

      const accent = isUser ? COLORS.crimson : isIdle ? COLORS.slate : COLORS.cyan;
      const haloFill = isUser
        ? COLORS.crimsonDim
        : isIdle
          ? 'rgba(100, 116, 139, 0.10)'
          : COLORS.cyanDim;

      hitBoxes.push({ id: hart.id, x: pt.x, y: pt.y, r: nodeR + 12 });

      // Selected Hart rotating targeting reticle
      if (isSelected) {
        ctx.save();
        ctx.translate(pt.x, pt.y);
        ctx.rotate(tSec * 0.6);
        ctx.beginPath();
        ctx.arc(0, 0, nodeR + 9, 0, Math.PI * 2);
        ctx.setLineDash([6, 4]);
        ctx.lineWidth = 1.6;
        ctx.strokeStyle = '#f8fafc';
        ctx.stroke();
        ctx.setLineDash([]);
        ctx.restore();
      } else if (isHovered) {
        ctx.beginPath();
        ctx.arc(pt.x, pt.y, nodeR + 7, 0, Math.PI * 2);
        ctx.lineWidth = 1;
        ctx.strokeStyle = 'rgba(226, 232, 240, 0.45)';
        ctx.stroke();
      }

      // Privilege Halo pulse
      const pulse = isIdle ? 0 : Math.sin(tSec * 4.2 + idx) * 2.2;
      ctx.beginPath();
      ctx.arc(pt.x, pt.y, nodeR + 4 + Math.max(0, pulse), 0, Math.PI * 2);
      ctx.fillStyle = haloFill;
      ctx.fill();

      // Main silicon core circle
      ctx.beginPath();
      ctx.arc(pt.x, pt.y, nodeR, 0, Math.PI * 2);
      ctx.fillStyle = '#0b121e';
      ctx.fill();
      ctx.lineWidth = isSelected ? 2.2 : 1.7;
      ctx.strokeStyle = accent;
      ctx.stroke();

      // Hart ID & Mode inside node
      ctx.textAlign = 'center';
      ctx.fillStyle = COLORS.textBright;
      ctx.font = `bold ${n <= 4 ? '10.5px' : '9.5px'} ui-monospace, SFMono-Regular, Menlo, monospace`;
      ctx.fillText(`HART-${hart.id}`, pt.x, pt.y - 4);

      ctx.fillStyle = accent;
      ctx.font = 'bold 8.5px ui-monospace, SFMono-Regular, Menlo, monospace';
      const privTxt = isUser ? 'U-MODE' : isIdle ? 'WFI' : 'S-MODE';
      ctx.fillText(privTxt, pt.x, pt.y + 7);

      if (hart.rcu_depth > 0) {
        ctx.fillStyle = COLORS.emerald;
        ctx.font = '7.5px ui-monospace, SFMono-Regular, Menlo, monospace';
        ctx.fillText(`RCU:${hart.rcu_depth}`, pt.x, pt.y + 16);
      }

      // RQ Count Pill Badge on top-right shoulder of Hart Node
      const badgeX = pt.x + nodeR - 4;
      const badgeY = pt.y - nodeR + 2;
      const hasRq = (hart.rq || 0) > 0;
      drawRoundedRect(ctx, badgeX - 15, badgeY - 8, 34, 14, 4);
      ctx.fillStyle = hasRq ? 'rgba(255, 176, 32, 0.22)' : 'rgba(15, 23, 42, 0.9)';
      ctx.fill();
      ctx.lineWidth = 1;
      ctx.strokeStyle = hasRq ? COLORS.amber : 'rgba(100, 116, 139, 0.45)';
      ctx.stroke();
      ctx.fillStyle = hasRq ? COLORS.amber : COLORS.textDim;
      ctx.font = 'bold 8.5px ui-monospace, SFMono-Regular, Menlo, monospace';
      ctx.fillText(`RQ:${hart.rq || 0}`, badgeX + 2, badgeY + 2);

      // Active Task Name + TID Readout below node
      const labelY = pt.y + nodeR + 14;
      const taskLabel = isIdle
        ? 'WFI_IDLE'
        : `T${hart.tid}:${String(hart.task).slice(0, 12)}`;
      ctx.font = '9px ui-monospace, SFMono-Regular, Menlo, monospace';
      ctx.fillStyle = isIdle ? COLORS.textDim : COLORS.textBright;
      ctx.fillText(taskLabel, pt.x, labelY);

      // Mini Deque Slot Blocks (6 circular-buffer preview slots under task readout)
      const slotCount = 6;
      const slotW = 7;
      const slotH = 5;
      const gap = 2;
      const totalW = slotCount * slotW + (slotCount - 1) * gap;
      const startX = pt.x - totalW * 0.5;
      const slotY = labelY + 5;
      const occ = Math.min(slotCount, hart.rq || 0);

      for (let s = 0; s < slotCount; s++) {
        const sx = startX + s * (slotW + gap);
        ctx.fillStyle =
          s < occ
            ? s === 0
              ? COLORS.cyan
              : s === occ - 1
                ? COLORS.amber
                : 'rgba(0, 240, 255, 0.65)'
            : 'rgba(51, 65, 85, 0.55)';
        ctx.fillRect(sx, slotY, slotW, slotH);
      }
    });

    state.hartHitBoxes = hitBoxes;
    ctx.restore();
  }

  function renderAndStepParticles(ctx, coords, cx, cy, dmaPort) {
    const alive = [];

    for (let i = 0; i < state.particles.length; i++) {
      const p = state.particles[i];
      p.t += p.speed;
      if (p.t >= 1) continue;
      alive.push(p);
      if (p.t < 0) continue;

      const t = p.t;

      if (p.kind === 'steal') {
        const src = coords[p.fromHart % coords.length];
        const dst = coords[p.toHart % coords.length];
        if (!src || !dst) continue;

        // Curved quadratic Bezier work-steal arc bowed gently away from center
        const mx = (src.x + dst.x) * 0.5;
        const my = (src.y + dst.y) * 0.5;
        const vx = mx - cx;
        const vy = my - cy;
        const len = Math.hypot(vx, vy) || 1;
        const ctrlX = mx + (vx / len) * 38 - (vy / len) * 18;
        const ctrlY = my + (vy / len) * 38 + (vx / len) * 18;

        // Faint full trajectory arc
        ctx.save();
        ctx.beginPath();
        ctx.moveTo(src.x, src.y);
        ctx.quadraticCurveTo(ctrlX, ctrlY, dst.x, dst.y);
        ctx.strokeStyle = `rgba(255, 176, 32, ${(1 - t) * 0.35})`;
        ctx.lineWidth = 1.6;
        ctx.setLineDash([4, 3]);
        ctx.stroke();
        ctx.setLineDash([]);

        // Comet head along Bezier
        const omt = 1 - t;
        const hx = omt * omt * src.x + 2 * omt * t * ctrlX + t * t * dst.x;
        const hy = omt * omt * src.y + 2 * omt * t * ctrlY + t * t * dst.y;

        const glow = ctx.createRadialGradient(hx, hy, 1, hx, hy, 10);
        glow.addColorStop(0, '#fff7ed');
        glow.addColorStop(0.4, COLORS.amber);
        glow.addColorStop(1, 'rgba(255, 42, 109, 0)');
        ctx.fillStyle = glow;
        ctx.beginPath();
        ctx.arc(hx, hy, 10, 0, Math.PI * 2);
        ctx.fill();

        if (p.label) {
          ctx.font = 'bold 8.5px ui-monospace, SFMono-Regular, Menlo, monospace';
          ctx.fillStyle = COLORS.amber;
          ctx.textAlign = 'center';
          ctx.fillText(p.label, hx, hy - 10);
        }
        ctx.restore();
      } else if (p.kind === 'ipi') {
        const dst = coords[p.toHart % coords.length];
        if (!dst) continue;

        ctx.save();
        // Cyan laser beam from CLINT nexus to target hart
        const alpha = Math.sin(t * Math.PI);
        ctx.beginPath();
        ctx.moveTo(cx, cy);
        ctx.lineTo(dst.x, dst.y);
        ctx.strokeStyle = `rgba(0, 240, 255, ${(alpha * 0.72).toFixed(2)})`;
        ctx.lineWidth = 2;
        ctx.stroke();

        const px = cx + (dst.x - cx) * t;
        const py = cy + (dst.y - cy) * t;
        ctx.beginPath();
        ctx.arc(px, py, 4.5, 0, Math.PI * 2);
        ctx.fillStyle = '#e0f2fe';
        ctx.fill();

        if (p.label) {
          ctx.font = 'bold 8px ui-monospace, SFMono-Regular, Menlo, monospace';
          ctx.fillStyle = COLORS.cyan;
          ctx.textAlign = 'center';
          ctx.fillText(p.label, px, py - 8);
        }
        ctx.restore();
      } else if (p.kind === 'cow') {
        const node = coords[p.hart % coords.length];
        if (!node) continue;

        ctx.save();
        const r = 24 + t * 38;
        const alpha = (1 - t) * 0.85;
        ctx.beginPath();
        ctx.arc(node.x, node.y, r, 0, Math.PI * 2);
        ctx.strokeStyle = `rgba(255, 42, 109, ${alpha.toFixed(2)})`;
        ctx.lineWidth = 2.2;
        ctx.stroke();

        ctx.beginPath();
        ctx.arc(node.x, node.y, r * 0.72, 0, Math.PI * 2);
        ctx.strokeStyle = `rgba(255, 42, 109, ${(alpha * 0.5).toFixed(2)})`;
        ctx.lineWidth = 1;
        ctx.stroke();

        if (p.label) {
          ctx.font = 'bold 8.5px ui-monospace, SFMono-Regular, Menlo, monospace';
          ctx.fillStyle = `rgba(255, 90, 140, ${Math.min(1, alpha * 1.3).toFixed(2)})`;
          ctx.textAlign = 'center';
          ctx.fillText(p.label, node.x, node.y - 32 - t * 12);
        }
        ctx.restore();
      } else if (p.kind === 'dma') {
        const dst = coords[p.toHart % coords.length];
        if (!dst) continue;

        ctx.save();
        let px;
        let py;
        if (t < 0.5) {
          const u = t * 2;
          px = dmaPort.x + (cx - dmaPort.x) * u;
          py = dmaPort.y + (cy - dmaPort.y) * u;
        } else {
          const u = (t - 0.5) * 2;
          px = cx + (dst.x - cx) * u;
          py = cy + (dst.y - cy) * u;
        }

        const glow = ctx.createRadialGradient(px, py, 1, px, py, 11);
        glow.addColorStop(0, '#ecfdf5');
        glow.addColorStop(0.45, COLORS.emerald);
        glow.addColorStop(1, 'rgba(16, 185, 129, 0)');
        ctx.fillStyle = glow;
        ctx.beginPath();
        ctx.arc(px, py, 11, 0, Math.PI * 2);
        ctx.fill();

        if (p.label) {
          ctx.font = 'bold 8.5px ui-monospace, SFMono-Regular, Menlo, monospace';
          ctx.fillStyle = COLORS.emerald;
          ctx.textAlign = 'center';
          ctx.fillText(p.label, px, py - 10);
        }
        ctx.restore();
      }
    }

    state.particles = alive;
  }

  /* =========================================================================
   * 3-Channel #fluxCanvas Substrate Oscilloscope
   * ========================================================================= */
  function renderFluxCanvas() {
    const { ctx, w, h, dpr } = fluxView;
    if (!ctx) return;

    ctx.save();
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    ctx.fillStyle = '#05090f';
    ctx.fillRect(0, 0, w, h);

    // Oscilloscope graticule
    ctx.lineWidth = 1;
    ctx.strokeStyle = 'rgba(0, 240, 255, 0.06)';
    ctx.beginPath();
    for (let i = 1; i < 4; i++) {
      const y = Math.round((h / 4) * i) + 0.5;
      ctx.moveTo(0, y);
      ctx.lineTo(w, y);
    }
    for (let x = 36; x < w; x += 36) {
      ctx.moveTo(x + 0.5, 0);
      ctx.lineTo(x + 0.5, h);
    }
    ctx.stroke();

    const padTop = 10;
    const padBot = 10;
    const plotH = Math.max(24, h - padTop - padBot);

    const drawChannel = (arr, minCeil, strokeHex, fillRgba) => {
      let maxV = minCeil;
      for (let i = 0; i < arr.length; i++) {
        if (arr[i] > maxV) maxV = arr[i];
      }
      const stepX = w / Math.max(1, arr.length - 1);

      ctx.beginPath();
      for (let i = 0; i < arr.length; i++) {
        const x = i * stepX;
        const norm = Math.min(1, arr[i] / maxV);
        const y = padTop + plotH * (1 - norm);
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      }
      ctx.lineWidth = 1.6;
      ctx.strokeStyle = strokeHex;
      ctx.shadowColor = strokeHex;
      ctx.shadowBlur = 6;
      ctx.stroke();
      ctx.shadowBlur = 0;

      // Subtle under-curve phosphor fill
      const lastVal = arr[arr.length - 1] || 0;
      const lastY = padTop + plotH * (1 - Math.min(1, lastVal / maxV));
      ctx.lineTo(w, h - padBot);
      ctx.lineTo(0, h - padBot);
      ctx.closePath();
      ctx.fillStyle = fillRgba;
      ctx.fill();

      // Live right-edge trace dot
      ctx.beginPath();
      ctx.arc(w - 2, lastY, 2.6, 0, Math.PI * 2);
      ctx.fillStyle = strokeHex;
      ctx.fill();
    };

    drawChannel(state.fluxHistory.hits, 120, COLORS.emerald, 'rgba(16, 185, 129, 0.08)');
    drawChannel(state.fluxHistory.sw, 260, COLORS.cyan, 'rgba(0, 240, 255, 0.09)');
    drawChannel(state.fluxHistory.ipi, 60, COLORS.amber, 'rgba(255, 176, 32, 0.11)');

    ctx.restore();
  }

  function animationLoop(nowMs) {
    renderSiliconCanvas(nowMs);
    renderFluxCanvas();
    window.requestAnimationFrame(animationLoop);
  }

  /* =========================================================================
   * X-Ray Tab Navigation & Interactive Controls Wiring
   * ========================================================================= */
  function activateXrayTab(tabName) {
    if (!tabName) return;
    if (dom.xrayTabs) {
      dom.xrayTabs.querySelectorAll('.xray-tab').forEach((btn) => {
        btn.classList.toggle('active', btn.dataset.tab === tabName);
      });
    }
    document.querySelectorAll('.xray-pane').forEach((pane) => {
      pane.classList.toggle('active', pane.id === `pane-${tabName}`);
    });
  }

  function toggleAutopilot() {
    state.autopilot = !state.autopilot;
    if (dom.btnAutopilot) {
      dom.btnAutopilot.classList.toggle('active', state.autopilot);
      dom.btnAutopilot.textContent = state.autopilot ? 'AUTOPILOT: ON' : 'AUTOPILOT: OFF';
    }
    synth.click();

    if (state.autopilotTimer) {
      window.clearInterval(state.autopilotTimer);
      state.autopilotTimer = null;
    }

    if (state.autopilot) {
      const fireNext = () => {
        const cmd = DIRECTIVE_ORDER[state.autopilotIdx % DIRECTIVE_ORDER.length];
        state.autopilotIdx = (state.autopilotIdx + 1) % DIRECTIVE_ORDER.length;
        dispatchDirective(cmd, true);
      };
      fireNext();
      state.autopilotTimer = window.setInterval(fireNext, 4500);
    }
  }

  function bindUiEvents() {
    // Resize observer for High-DPI canvases
    window.addEventListener('resize', resizeCanvases);
    if (typeof ResizeObserver !== 'undefined') {
      const ro = new ResizeObserver(() => resizeCanvases());
      if (dom.siliconCanvas && dom.siliconCanvas.parentElement) {
        ro.observe(dom.siliconCanvas.parentElement);
      }
      if (dom.fluxCanvas && dom.fluxCanvas.parentElement) {
        ro.observe(dom.fluxCanvas.parentElement);
      }
    }

    // Canvas Hart Node hit-testing (click + pointer hover)
    if (dom.siliconCanvas) {
      const getCanvasPoint = (e) => {
        const rect = dom.siliconCanvas.getBoundingClientRect();
        return { x: e.clientX - rect.left, y: e.clientY - rect.top };
      };

      dom.siliconCanvas.addEventListener('mousemove', (e) => {
        const pt = getCanvasPoint(e);
        const hit = state.hartHitBoxes.find(
          (b) => Math.hypot(pt.x - b.x, pt.y - b.y) <= b.r
        );
        state.hoveredHart = hit ? hit.id : -1;
        dom.siliconCanvas.style.cursor = hit ? 'pointer' : 'crosshair';
      });

      dom.siliconCanvas.addEventListener('mouseleave', () => {
        state.hoveredHart = -1;
      });

      dom.siliconCanvas.addEventListener('click', (e) => {
        const pt = getCanvasPoint(e);
        const hit = state.hartHitBoxes.find(
          (b) => Math.hypot(pt.x - b.x, pt.y - b.y) <= b.r
        );
        if (hit) {
          state.selectedHart = hit.id;
          synth.click();
          if (state.latestTelem) {
            updateHartInspector(state.latestTelem);
            updateSchedLab(state.latestTelem);
          }
        }
      });
    }

    // Left Column: 8 Bare-Metal Directives
    if (dom.directiveList) {
      dom.directiveList.addEventListener('click', (e) => {
        const card = e.target.closest('.directive-card');
        if (!card || !card.dataset.cmd) return;
        dispatchDirective(card.dataset.cmd, true);
      });
    }

    // Masthead Controls
    if (dom.btnSmp4) {
      dom.btnSmp4.addEventListener('click', () => requestReboot(4));
    }
    if (dom.btnSmp8) {
      dom.btnSmp8.addEventListener('click', () => requestReboot(8));
    }
    if (dom.btnReboot) {
      dom.btnReboot.addEventListener('click', () => requestReboot(state.currentSmp));
    }
    if (dom.btnAutopilot) {
      dom.btnAutopilot.addEventListener('click', toggleAutopilot);
    }
    if (dom.btnCrt) {
      dom.btnCrt.addEventListener('click', () => {
        const on = document.body.classList.toggle('crt-enabled');
        dom.btnCrt.classList.toggle('active', on);
        dom.btnCrt.textContent = on ? 'CRT: ON' : 'CRT: OFF';
        synth.click();
      });
    }
    if (dom.btnAudio) {
      dom.btnAudio.addEventListener('click', () => {
        const on = synth.toggle();
        dom.btnAudio.classList.toggle('active', on);
        dom.btnAudio.textContent = on ? 'SYNTH: ON' : 'SYNTH: OFF';
      });
    }

    // X-Ray Tabs
    if (dom.xrayTabs) {
      dom.xrayTabs.addEventListener('click', (e) => {
        const btn = e.target.closest('.xray-tab');
        if (!btn || !btn.dataset.tab) return;
        activateXrayTab(btn.dataset.tab);
        synth.click();
      });
    }

    // Tab 01: Deque Row Click -> Select Hart + Step swtch.S + Scan @TASKS
    if (dom.liveDequesGrid) {
      dom.liveDequesGrid.addEventListener('click', (e) => {
        const row = e.target.closest('.hart-dq-row');
        if (!row) return;
        state.selectedHart = Number(row.dataset.hart) || 0;
        synth.click();
        if (state.latestTelem) {
          updateHartInspector(state.latestTelem);
          updateSchedLab(state.latestTelem);
        }
      });
    }
    if (dom.btnStepSwtch) {
      dom.btnStepSwtch.addEventListener('click', stepSwtchPipeline);
    }
    if (dom.btnRefreshTasks) {
      dom.btnRefreshTasks.addEventListener('click', () => {
        synth.click();
        sendCommand('tasks');
      });
    }

    // Tab 02: Sv39 VA Decoder Input + Preset Buttons + CoW Stepper
    if (dom.vaInput) {
      dom.vaInput.addEventListener('input', renderSv39Decoder);
    }
    document.querySelectorAll('[data-va]').forEach((btn) => {
      btn.addEventListener('click', () => {
        if (dom.vaInput) {
          dom.vaInput.value = btn.dataset.va;
          renderSv39Decoder();
          synth.click();
        }
      });
    });
    if (dom.btnStepCow) {
      dom.btnStepCow.addEventListener('click', () => {
        if (state.cowAnimTimer) {
          window.clearInterval(state.cowAnimTimer);
          state.cowAnimTimer = null;
        }
        setCowStep(state.cowStep + 1);
        synth.click();
      });
    }

    // Tab 04: Binary Buddy Order Hover / Click -> XOR Buddy PA Calculator
    if (dom.buddyPyramid) {
      const handleBuddyPick = (e, playSound) => {
        const row = e.target.closest('.buddy-row');
        if (!row) return;
        const ord = Number(row.dataset.order);
        if (ord !== state.selectedBuddyOrder || playSound) {
          updateBuddyXorSample(ord);
          if (playSound) synth.click();
        }
      };
      dom.buddyPyramid.addEventListener('mouseover', (e) => handleBuddyPick(e, false));
      dom.buddyPyramid.addEventListener('click', (e) => handleBuddyPick(e, true));
    }

    // UART0 Serial Console Form & Purge
    if (dom.btnClearConsole) {
      dom.btnClearConsole.addEventListener('click', () => {
        if (dom.uartLog) dom.uartLog.innerHTML = '';
        synth.click();
      });
    }
    if (dom.uartForm && dom.uartInput) {
      dom.uartForm.addEventListener('submit', (e) => {
        e.preventDefault();
        const cmd = dom.uartInput.value.trim();
        if (!cmd) return;
        state.uartHistory.push(cmd);
        state.uartHistIdx = state.uartHistory.length;
        dom.uartInput.value = '';

        if (DIRECTIVE_ORDER.includes(cmd)) {
          dispatchDirective(cmd, false);
        } else {
          synth.click();
          sendCommand(cmd);
        }
      });

      dom.uartInput.addEventListener('keydown', (e) => {
        if (state.uartHistory.length === 0) return;
        if (e.key === 'ArrowUp') {
          e.preventDefault();
          state.uartHistIdx = Math.max(0, state.uartHistIdx - 1);
          dom.uartInput.value = state.uartHistory[state.uartHistIdx] || '';
        } else if (e.key === 'ArrowDown') {
          e.preventDefault();
          state.uartHistIdx = Math.min(state.uartHistory.length, state.uartHistIdx + 1);
          dom.uartInput.value = state.uartHistory[state.uartHistIdx] || '';
        }
      });
    }
  }

  /* =========================================================================
   * Boot Initialization
   * ========================================================================= */
  function init() {
    resizeCanvases();
    renderSv39Decoder();
    updateBuddyXorSample(2);

    // Seed initial hardware views immediately so zero panels appear empty during SSE handshake
    const seedTelem = twin.buildTelemSnapshot();
    state.latestTelem = seedTelem;
    updateMastheadAndKpis(seedTelem);
    updateHartInspector(seedTelem);
    updateSchedLab(seedTelem);
    updateVmLabStats(seedTelem);
    updateSyncRcuLab(seedTelem);
    updateMemoryLab(seedTelem);
    updateVirtioLab(seedTelem);
    handleTasks(twin.buildTasksSnapshot());

    bindUiEvents();
    connectLiveSSE();
    window.requestAnimationFrame(animationLoop);
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    init();
  }
})();
