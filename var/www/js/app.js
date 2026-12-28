/* tiBackup web UI — Alpine application root.
 * Drives the whole admin panel against the daemon's /api + /ws endpoints.
 * No build step: one Alpine component, plain fetch, vendored libs. */

// Default objects so the (hidden) editor modals never bind against null —
// Alpine still evaluates x-show'd bindings, so job/pbsForm must always be objects.
function blankJob() {
  return {
    name: "", device: "", partition_uuid: "", backupdirs: [],
    delete_add_file_on_dest: false, start_backup_on_hotplug: false,
    save_log: true, compare_via_checksum: false, umount_after_backup: true,
    notify: false, notifyRecipients: "",
    scriptBeforeBackup: "", scriptAfterBackup: "",
    intervalType: 0, intervalTime: "00:00", intervalDay: 0,
    encLUKSType: 0, encLUKSFilePath: "",
    pbs: false, pbs_server_uuid: "", pbs_server_storage: "", pbs_backup_ids: [], pbs_dest_folder: "",
    ssh: false, ssh_targets: [],
  };
}
function blankPbs() {
  return { uuid: "", name: "", host: "", port: 8007, username: "", password: "", fingerprint: "", keyfile: "", keypass: "" };
}
function blankSsh() {
  // hostkey is set when the admin confirms the key shown by "Test connection" and
  // rides along in the save payload; fingerprint is only for display.
  return { uuid: "", name: "", host: "", port: 22, username: "", keyfile: "", keypass: "", hostkey: "", fingerprint: "", hostkey_set: false };
}

// Daemon-log levels, ordered by severity. The daemon writes "[LEVEL]" into every
// line (see logging.cpp); the Log tab filters by it, hiding DEBUG by default.
const LOG_LEVELS = { debug: 0, info: 1, warn: 2, error: 3, crit: 4 };
function logLevelOf(line) {
  const m = String(line).match(/\[(DEBUG|INFO|WARN|ERROR|CRIT)\]/);
  return m ? m[1].toLowerCase() : "info";   // untagged lines stay visible
}

function app() {
  return {
    // ---- view state -------------------------------------------------------
    view: "loading",          // loading | setup | login | app
    page: "dashboard",        // dashboard | pbs | ssh | settings | logs
    theme: localStorage.getItem("theme") || "dark",
    busy: false,
    wsLive: false,
    toasts: [],
    aboutOpen: false,

    // auth forms
    loginPw: "", loginErr: "",
    setupCode: "", setupPw: "", setupPw2: "", setupErr: "",

    // dashboard data
    health: {}, jobs: [],
    // logs tab: daemon log (level-filtered) + run logs grouped by job
    runs: [], runText: "", runOpen: false,
    logLines: [], logLevel: "info", openGroups: {},
    // rsync per-job logs (grouped by job) + live run-log tail state
    rsyncRuns: [], openRsyncGroups: {},
    runLive: false, runFile: "", runName: "", runOffset: 0, runTimer: null, runTailBusy: false,
    runTruncated: false, runKind: "", runJob: "", runFullLoading: false,
    pollTimer: null,

    // devices (loaded for the job editor)
    devices: [],

    // job editor
    editorOpen: false, editorNew: false, editorTab: "general", editorOrigName: "",
    job: blankJob(), editorDevname: "", editorMountDir: "", partInfo: null, mountBusy: false,
    folderSource: "", folderDest: "", folderEditIndex: -1,

    // pbs
    pbs: [], pbsEditorOpen: false, pbsForm: blankPbs(), pbsTest: "", pbsTrust: null,
    // pbs data used inside the job editor
    pbsDatastores: [], pbsGroups: [],

    // ssh
    ssh: [], sshEditorOpen: false, sshForm: blankSsh(), sshTest: "", sshTrust: null,

    // settings
    prefs: null,
    testMailTo: "", testMailBusy: false,

    // script editor
    scriptOpen: false, scriptDir: "", scriptName: "", scriptContent: "", scriptField: "",

    // path picker (native-style file browser)
    pickerOpen: false, pickerMode: "src", pickerUuid: "", pickerSshUuid: "", pickerFiles: false,
    pickerBase: "", pickerPath: "", pickerParent: "", pickerEntries: [],
    pickerResolve: null, pickerSel: "", pickerSort: { key: "name", dir: 1 },
    pickerCreating: false, pickerNewName: "",
    folderIcon: '<svg viewBox="0 0 24 24" class="fi"><path d="M10 4H4a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h16a2 2 0 0 0 2-2V8a2 2 0 0 0-2-2h-8l-2-2z" fill="#5b8def"/></svg>',
    fileIcon: '<svg viewBox="0 0 24 24" class="fi"><path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8l-6-6z" fill="#9aa4b2"/><path d="M14 2v6h6z" fill="#ced6e0"/></svg>',

    // -----------------------------------------------------------------------
    async init() {
      document.documentElement.dataset.theme = this.theme;
      window.addEventListener("unauthorized", () => {
        api.csrf = null; this.stopPoll(); window.liveSocket.close(); this.wsLive = false;
        if (this.view === "app") this.view = "login";
      });
      try {
        const s = await api.get("/api/auth/status");
        if (s.setupRequired) this.view = "setup";
        else if (s.authenticated) { api.csrf = s.csrf; await this.enterApp(); }
        else this.view = "login";
      } catch (e) { this.view = "login"; }
    },

    toggleTheme() {
      this.theme = this.theme === "dark" ? "light" : "dark";
      localStorage.setItem("theme", this.theme);
      document.documentElement.dataset.theme = this.theme;
    },

    toast(msg, kind) {
      const id = Date.now() + Math.random();
      this.toasts.push({ id, msg, kind: kind || "ok" });
      setTimeout(() => { this.toasts = this.toasts.filter((t) => t.id !== id); }, 4000);
    },

    // ---- auth -------------------------------------------------------------
    async doSetup() {
      this.setupErr = "";
      if (this.setupPw.length < 8) { this.setupErr = "Password must be at least 8 characters."; return; }
      if (this.setupPw !== this.setupPw2) { this.setupErr = "Passwords do not match."; return; }
      this.busy = true;
      try {
        const r = await api.post("/api/setup", { password: this.setupPw, code: this.setupCode });
        api.csrf = r.csrf; this.setupPw = this.setupPw2 = this.setupCode = "";
        await this.enterApp();
      } catch (e) { this.setupErr = e.message; }
      this.busy = false;
    },
    async doLogin() {
      this.loginErr = ""; this.busy = true;
      try {
        const r = await api.post("/api/auth/login", { password: this.loginPw });
        api.csrf = r.csrf; this.loginPw = "";
        await this.enterApp();
      } catch (e) { this.loginErr = e.message || "Sign in failed"; }
      this.busy = false;
    },
    async doLogout() {
      try { await api.post("/api/auth/logout"); } catch (e) {}
      api.csrf = null; this.stopPoll(); window.liveSocket.close(); this.wsLive = false;
      this.view = "login";
    },

    // ---- navigation -------------------------------------------------------
    async enterApp() {
      this.view = "app";
      this.connectLive();
      this.go("dashboard");
    },
    go(p) {
      this.page = p;
      if (p === "dashboard") this.loadDashboard();
      else if (p === "pbs") this.loadPbs();
      else if (p === "ssh") this.loadSsh();
      else if (p === "settings") this.loadPrefs();
      else if (p === "logs") this.loadLogs();
    },

    // ---- live channel (WebSocket, polling fallback) -----------------------
    connectLive() {
      window.liveSocket.connect(
        (msg) => this.onLiveMessage(msg),
        () => { this.wsLive = true; this.stopPoll(); },
        () => { this.wsLive = false; this.startPoll(); }
      );
    },
    onLiveMessage(msg) {
      if (msg.type === "jobStatus") {
        const j = this.jobs.find((x) => x.name === msg.name);
        if (j) j.status = msg.status;
        // A run just started/finished: refresh the run lists so a new run row and
        // the running highlight appear without a manual refresh (doesn't touch the
        // daemon-log buffer, unlike loadLogs).
        if (this.page === "logs") this.refreshRuns();
        // If the live-tailed run's job just stopped, do a final poll and stop.
        if (this.runLive && msg.name === this.runName && msg.status !== "running") this.tickRunTail();
      } else if (msg.type === "logTail") {
        this.pushLog(msg.line);
        if (this.page === "logs") this.scrollLog();
      }
    },
    startPoll() {
      this.stopPoll();
      if (this.view !== "app") return;
      this.pollTimer = setInterval(() => { if (this.page === "dashboard") this.loadDashboard(true); }, 5000);
    },
    stopPoll() { if (this.pollTimer) { clearInterval(this.pollTimer); this.pollTimer = null; } },

    // ---- dashboard --------------------------------------------------------
    async loadDashboard(silent) {
      try {
        const [h, j] = await Promise.all([
          api.get("/api/health"), api.get("/api/jobs"),
        ]);
        this.health = h; this.jobs = j;
      } catch (e) { if (!silent) console.error(e); }
    },
    scrollLog() {
      this.$nextTick(() => { const el = this.$refs.logbox; if (el) el.scrollTop = el.scrollHeight; });
    },
    get runningCount() { return this.jobs.filter((j) => j.status === "running").length; },
    isRunning(name) { return this.jobs.some((j) => j.name === name && j.status === "running"); },
    statusClass(s) { return "badge badge-" + s; },

    async startJob(name) {
      try {
        const r = await api.post("/api/jobs/" + encodeURIComponent(name) + "/start");
        if (!r.started) this.toast("Could not start: " + name, "error");
        else this.toast(r.queued ? "Queued, another backup is using the drive: " + name : "Backup started: " + name);
      } catch (e) { this.toast("Could not start: " + e.message, "error"); }
    },
    // Only a waiting job can be cancelled; it may have started in the meantime (409).
    async cancelJob(name) {
      try { await api.post("/api/jobs/" + encodeURIComponent(name) + "/cancel"); this.toast("Cancelled: " + name); }
      catch (e) { this.toast("Could not cancel: " + e.message, "error"); }
      this.loadDashboard(true);
    },
    async deleteJob(name) {
      if (!confirm("Delete backup job \"" + name + "\"?")) return;
      try { await api.del("/api/jobs/" + encodeURIComponent(name)); this.toast("Job deleted"); this.loadDashboard(); }
      catch (e) { this.toast("Delete failed: " + e.message, "error"); }
    },

    // ---- job editor -------------------------------------------------------
    emptyJob() { return blankJob(); },
    async newJob() {
      this.job = this.emptyJob(); this.editorNew = true; this.editorTab = "general"; this.editorOrigName = "";
      this.editorDevname = ""; this.editorMountDir = ""; this.partInfo = null; this.resetFolderForm();
      this.editorOpen = true;
      await Promise.all([this.loadDevices(), this.loadPbs(), this.loadSsh()]);
    },
    async editJob(name) {
      try {
        const job = await api.get("/api/jobs/" + encodeURIComponent(name));
        if (!job.backupdirs) job.backupdirs = [];
        // Normalise SSH targets: ensure arrays + per-target draft input fields.
        job.ssh_targets = (job.ssh_targets || []).map((t) => ({
          server_uuid: t.server_uuid, backupdirs: t.backupdirs || [], _src: "", _dst: "",
        }));
        const wantUuid = job.partition_uuid;
        this.editorNew = false; this.editorTab = "general"; this.editorOrigName = name;
        this.editorMountDir = ""; this.partInfo = null; this.resetFolderForm();
        // Devices must be loaded before binding the partition: the partition
        // <select> only shows the stored UUID if its <option> already exists.
        await Promise.all([this.loadDevices(), this.loadPbs()]);
        const d = this.devices.find((x) => x.partitions.some((p) => p.uuid === wantUuid));
        // Bind the job with the partition cleared and set the device first so its
        // <option>s render; then (next tick, once they exist) apply the UUID so
        // x-model can select it. Without this two-step, a cold first-open binds the
        // value before the options exist and the select stays blank until reopened.
        job.partition_uuid = "";
        this.job = job;
        this.editorDevname = d ? d.devname : "";
        this.editorOpen = true;
        await this.$nextTick();
        this.job.partition_uuid = wantUuid;
        this.refreshPartInfo();
      } catch (e) { this.toast("Could not load job: " + e.message, "error"); }
    },
    async loadDevices() {
      try { this.devices = await api.get("/api/devices"); } catch (e) { this.devices = []; }
    },
    get editorPartitions() {
      const d = this.devices.find((x) => x.devname === this.editorDevname);
      return d ? d.partitions : [];
    },
    get selectedPartType() {
      const p = this.editorPartitions.find((x) => x.uuid === this.job.partition_uuid);
      if (p) return p.type;
      return this.partInfo && this.partInfo.type ? this.partInfo.type : "";
    },
    onDeviceChange() {
      this.job.partition_uuid = ""; this.editorMountDir = ""; this.partInfo = null;
      const d = this.devices.find((x) => x.devname === this.editorDevname);
      this.job.device = d ? (d.vendor + " " + d.model + " (" + d.devname + ")").trim() : "";
    },
    onPartitionChange() { this.editorMountDir = ""; this.refreshPartInfo(); },
    // partInfo (from GET /api/devices/partition/<uuid>) is the single source of truth
    // for mount state; editorMountDir is kept in lockstep with it (used for dest gating
    // + %MNTBACKUPDIR% rewriting). Detects external mounts too (backend reads /proc/mounts).
    async refreshPartInfo() {
      if (!this.job.partition_uuid) { this.partInfo = null; this.editorMountDir = ""; return; }
      try {
        this.partInfo = await api.get("/api/devices/partition/" + encodeURIComponent(this.job.partition_uuid));
        this.editorMountDir = this.partInfo.mounted ? this.partInfo.mountDir : "";
      } catch (e) { this.partInfo = null; this.editorMountDir = ""; }
    },
    async mountForBrowse() {
      if (!this.job.partition_uuid) { this.toast("Select a partition first", "error"); return; }
      this.mountBusy = true;
      try {
        await api.post("/api/devices/partition/" + encodeURIComponent(this.job.partition_uuid) + "/mount",
          { luksType: this.job.encLUKSType, luksFilePath: this.job.encLUKSFilePath });
        await this.refreshPartInfo();
        this.toast(this.editorMountDir ? "Mounted at " + this.editorMountDir : "Mounted");
      } catch (e) { this.toast("Mount failed: " + e.message, "error"); }
      finally { this.mountBusy = false; }
    },
    async umountForBrowse() {
      if (!this.job.partition_uuid) return;
      this.mountBusy = true;
      try {
        await api.post("/api/devices/partition/" + encodeURIComponent(this.job.partition_uuid) + "/umount");
        await this.refreshPartInfo();
        this.toast("Unmounted");
      } catch (e) { this.toast("Unmount failed: " + e.message, "error"); await this.refreshPartInfo(); }
      finally { this.mountBusy = false; }
    },
    get folderEditing() { return this.folderEditIndex >= 0; },
    addFolder() {
      const src = this.folderSource.trim(), dst = this.folderDest.trim();
      if (!src || !dst) { this.toast("Source and destination required", "error"); return; }
      if (this.folderEditIndex >= 0) {
        this.job.backupdirs.splice(this.folderEditIndex, 1, { source: src, dest: dst });
      } else {
        this.job.backupdirs.push({ source: src, dest: dst });
      }
      this.resetFolderForm();
    },
    editFolder(i) {
      const f = this.job.backupdirs[i];
      this.folderSource = f.source; this.folderDest = f.dest; this.folderEditIndex = i;
    },
    cancelFolderEdit() { this.resetFolderForm(); },
    resetFolderForm() { this.folderSource = ""; this.folderDest = ""; this.folderEditIndex = -1; },
    removeFolder(i) {
      this.job.backupdirs.splice(i, 1);
      if (this.folderEditIndex === i) this.resetFolderForm();
      else if (this.folderEditIndex > i) this.folderEditIndex--;
    },

    async saveJob() {
      if (!this.job.name) { this.toast("Job name required", "error"); return; }
      this.busy = true;
      try {
        if (this.editorNew) await api.post("/api/jobs", this.job);
        else await api.put("/api/jobs/" + encodeURIComponent(this.editorOrigName || this.job.name), this.job);
        this.editorOpen = false; this.toast("Job saved");
        this.loadDashboard();
      } catch (e) { this.toast("Save failed: " + e.message, "error"); }
      this.busy = false;
    },

    // ---- PBS --------------------------------------------------------------
    async loadPbs() { try { this.pbs = await api.get("/api/pbs"); } catch (e) { this.pbs = []; } },
    newPbs() { this.pbsForm = blankPbs(); this.pbsTest = ""; this.pbsTrust = null; this.pbsEditorOpen = true; },
    async editPbs(uuid) {
      try { const s = await api.get("/api/pbs/" + encodeURIComponent(uuid)); s.password = ""; s.keypass = ""; this.pbsForm = s; this.pbsTest = ""; this.pbsTrust = null; this.pbsEditorOpen = true; }
      catch (e) { this.toast(e.message, "error"); }
    },
    async savePbs() {
      if (!this.pbsForm.name || !this.pbsForm.host) { this.toast("Name and host required", "error"); return; }
      this.busy = true;
      try {
        if (this.pbsForm.uuid) await api.put("/api/pbs/" + encodeURIComponent(this.pbsForm.uuid), this.pbsForm);
        else await api.post("/api/pbs", this.pbsForm);
        this.pbsEditorOpen = false; this.toast("PBS server saved"); this.loadPbs();
      } catch (e) { this.toast("Save failed: " + e.message, "error"); }
      this.busy = false;
    },
    async deletePbs(uuid) {
      if (!confirm("Remove this PBS server?")) return;
      try { await api.del("/api/pbs/" + encodeURIComponent(uuid)); this.toast("PBS server removed"); this.loadPbs(); }
      catch (e) { this.toast("Delete failed: " + e.message, "error"); }
    },
    // The daemon logs in only if the server presents the fingerprint in the form. An
    // unknown or different one is shown (pbsTrust) and adopted only when the admin
    // confirms it: whoever answers could be somebody else after the password.
    async testPbs() {
      this.pbsTest = "…"; this.pbsTrust = null;
      const f = this.pbsForm;
      try {
        const r = await api.post("/api/pbs/test", f.uuid ? { uuid: f.uuid, fingerprint: f.fingerprint } : f);
        if (r.state === "unpinned" || r.state === "mismatch") {
          this.pbsTest = "";
          this.pbsTrust = { changed: r.state === "mismatch", expected: r.expected, fingerprint: r.fingerprint };
        } else if (r.ok) {
          this.pbsTest = "Connection OK (" + r.status + ")";
        } else {
          this.pbsTest = r.state === "error" ? "Failed: no secure connection to the server" : "Failed (" + r.status + ")";
        }
      } catch (e) { this.pbsTest = "Failed: " + e.message; }
    },
    async trustPbs() {
      this.pbsForm.fingerprint = this.pbsTrust.fingerprint;
      await this.testPbs();
      if (!this.pbsTrust) this.pbsTest += " — Save to keep the fingerprint";
    },
    // job-editor PBS helpers
    async loadDatastores() {
      this.pbsDatastores = []; this.pbsGroups = [];
      if (!this.job.pbs_server_uuid) return;
      try { this.pbsDatastores = await api.get("/api/pbs/" + encodeURIComponent(this.job.pbs_server_uuid) + "/datastores"); }
      catch (e) { this.toast("PBS: " + e.message, "error"); }
    },
    async loadGroups() {
      this.pbsGroups = [];
      if (!this.job.pbs_server_uuid || !this.job.pbs_server_storage) return;
      try { this.pbsGroups = await api.get("/api/pbs/" + encodeURIComponent(this.job.pbs_server_uuid) + "/datastores/" + encodeURIComponent(this.job.pbs_server_storage) + "/groups"); }
      catch (e) { this.toast("PBS: " + e.message, "error"); }
    },
    groupId(g) { return (g["backup-type"] || g.backuptype || "") + "/" + (g["backup-id"] || g.backupid || ""); },
    togglePbsGroup(id) {
      const i = this.job.pbs_backup_ids.indexOf(id);
      if (i >= 0) this.job.pbs_backup_ids.splice(i, 1); else this.job.pbs_backup_ids.push(id);
    },

    // ---- SSH --------------------------------------------------------------
    async loadSsh() { try { this.ssh = await api.get("/api/ssh"); } catch (e) { this.ssh = []; } },
    newSsh() { this.sshForm = blankSsh(); this.sshTest = ""; this.sshTrust = null; this.sshEditorOpen = true; },
    async editSsh(uuid) {
      try {
        const s = await api.get("/api/ssh/" + encodeURIComponent(uuid));
        s.keypass = ""; s.hostkey = ""; s.fingerprint = "";
        this.sshForm = s; this.sshTest = ""; this.sshTrust = null; this.sshEditorOpen = true;
      } catch (e) { this.toast(e.message, "error"); }
    },
    async saveSsh() {
      if (!this.sshForm.name || !this.sshForm.host || !this.sshForm.username) { this.toast("Name, host and username required", "error"); return; }
      this.busy = true;
      try {
        if (this.sshForm.uuid) await api.put("/api/ssh/" + encodeURIComponent(this.sshForm.uuid), this.sshForm);
        else await api.post("/api/ssh", this.sshForm);
        this.sshEditorOpen = false; this.toast("SSH server saved"); this.loadSsh();
      } catch (e) { this.toast("Save failed: " + e.message, "error"); }
      this.busy = false;
    },
    async deleteSsh(uuid) {
      if (!confirm("Remove this SSH server?")) return;
      try { await api.del("/api/ssh/" + encodeURIComponent(uuid)); this.toast("SSH server removed"); this.loadSsh(); }
      catch (e) { this.toast("Delete failed: " + e.message, "error"); }
    },
    // Same procedure as testPbs(), with the SSH host key.
    async testSsh() {
      this.sshTest = "…"; this.sshTrust = null;
      const f = this.sshForm;
      try {
        const r = await api.post("/api/ssh/test", f.uuid ? { uuid: f.uuid, hostkey: f.hostkey } : f);
        if (r.state === "unpinned" || r.state === "mismatch") {
          this.sshTest = "";
          this.sshTrust = { changed: r.state === "mismatch", expected: r.expected || "", fingerprint: r.fingerprint, hostkey: r.hostkey };
        } else {
          this.sshTest = r.ok ? "Connection OK" : "Failed" + (r.message ? ": " + r.message : "");
          this.sshForm.fingerprint = r.fingerprint || "";
        }
      } catch (e) { this.sshTest = "Failed: " + e.message; }
    },
    async trustSsh() {
      // Goes along in the save payload; a saved server keeps its old key until then.
      this.sshForm.hostkey = this.sshTrust.hostkey;
      await this.testSsh();
      if (!this.sshTrust) this.sshTest += " — Save to keep the host key";
    },
    // job-editor SSH helpers
    sshHasTarget(uuid) { return this.job.ssh_targets.some((t) => t.server_uuid === uuid); },
    toggleSshTarget(uuid) {
      const i = this.job.ssh_targets.findIndex((t) => t.server_uuid === uuid);
      if (i >= 0) this.job.ssh_targets.splice(i, 1);
      else this.job.ssh_targets.push({ server_uuid: uuid, backupdirs: [], _src: "", _dst: "" });
    },
    sshName(uuid) { const s = this.ssh.find((x) => x.uuid === uuid); return s ? s.name : uuid; },
    sshVerified(uuid) { const s = this.ssh.find((x) => x.uuid === uuid); return !!(s && s.hostkey_set); },
    addSshFolder(ti) {
      const t = this.job.ssh_targets[ti];
      const src = (t._src || "").trim(), dst = (t._dst || "").trim();
      if (!src || !dst) { this.toast("Source and destination required", "error"); return; }
      t.backupdirs.push({ source: src, dest: dst });
      t._src = ""; t._dst = "";
    },
    removeSshFolder(ti, fi) { this.job.ssh_targets[ti].backupdirs.splice(fi, 1); },
    async pickSshSource(ti) {
      const t = this.job.ssh_targets[ti];
      if (!this.sshVerified(t.server_uuid)) { this.toast("Test the SSH connection first (SSH-Server page)", "error"); return; }
      const p = await this.openPicker("sshsrc", { sshUuid: t.server_uuid, files: false });
      if (p) t._src = p;
    },
    async pickSshDest(ti) {
      if (!this.editorMountDir) { this.toast("Mount the partition first (General tab)", "error"); return; }
      const p = await this.openPicker("dest", { uuid: this.job.partition_uuid, files: false });
      if (p) this.job.ssh_targets[ti]._dst = this.toGeneric(p);
    },
    async pickSshKeyfile() {
      const p = await this.openPicker("keyfile", { files: true });
      if (p) this.sshForm.keyfile = p;
    },

    // ---- settings ---------------------------------------------------------
    async loadPrefs() { try { this.prefs = await api.get("/api/prefs"); } catch (e) { this.toast(e.message, "error"); } },
    // Send a test mail using the current (possibly unsaved) SMTP form values. The
    // password rides along only if the admin typed one (write-only); otherwise the
    // server uses the stored password.
    async sendTestMail() {
      const to = (this.testMailTo || "").trim();
      if (!to) { this.toast("Enter a test recipient", "error"); return; }
      this.testMailBusy = true;
      try {
        await api.post("/api/prefs/test-mail", { recipient: to, smtp: this.prefs.smtp });
        this.toast("Test mail sent to " + to);
      } catch (e) { this.toast("Test mail failed: " + e.message, "error"); }
      finally { this.testMailBusy = false; }
    },
    async savePrefs() {
      this.busy = true;
      try { await api.put("/api/prefs", this.prefs); this.toast("Settings saved"); }
      catch (e) { this.toast("Save failed: " + e.message, "error"); }
      this.busy = false;
    },

    // ---- logs -------------------------------------------------------------
    async loadLogs() {
      try {
        const [runs, main, rsync] = await Promise.all([
          api.get("/api/logs/runs"), api.get("/api/logs/main?lines=200"), api.get("/api/logs/rsync"),
        ]);
        this.runs = runs;
        this.rsyncRuns = rsync;
        this.logLines = [];
        this.pushLog(main.text);
        this.scrollLog();
      } catch (e) { console.error(e); }
    },
    // Refresh only the run lists (not the daemon-log buffer) — used on live status changes.
    async refreshRuns() {
      try {
        const [runs, rsync] = await Promise.all([
          api.get("/api/logs/runs"), api.get("/api/logs/rsync"),
        ]);
        this.runs = runs; this.rsyncRuns = rsync;
      } catch (e) { /* transient; keep current lists */ }
    },
    pushLog(text) {
      for (const line of String(text).split("\n")) {
        if (!line.trim()) continue;
        this.logLines.push({ level: logLevelOf(line), text: line });
      }
      if (this.logLines.length > 1000) this.logLines.splice(0, this.logLines.length - 1000);
    },
    // Daemon log filtered to the selected minimum level (DEBUG hidden unless chosen).
    get visibleLog() {
      const min = LOG_LEVELS[this.logLevel] ?? 1;
      return this.logLines
        .filter((l) => (LOG_LEVELS[l.level] ?? 1) >= min)
        .map((l) => l.text)
        .join("\n");
    },
    // Same as visibleLog, but the [LEVEL] token is wrapped in a coloured span.
    // The whole line is HTML-escaped first, so log text can never inject markup.
    get visibleLogHtml() {
      const min = LOG_LEVELS[this.logLevel] ?? 1;
      const esc = (s) => s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
      return this.logLines
        .filter((l) => (LOG_LEVELS[l.level] ?? 1) >= min)
        .map((l) => esc(l.text).replace(/\[(DEBUG|INFO|WARN|ERROR|CRIT)\]/,
          (m, lv) => `<span class="lvl lvl-${lv.toLowerCase()}">${m}</span>`))
        .join("\n");
    },
    // Run logs grouped by job name; newest run first within each group.
    get runGroups() {
      const m = {};
      for (const r of this.runs) (m[r.name] || (m[r.name] = [])).push(r);
      return Object.keys(m).sort().map((name) => ({
        name,
        runs: m[name].slice().sort((a, b) => (a.date < b.date ? 1 : a.date > b.date ? -1 : 0)),
      }));
    },
    toggleGroup(name) { this.openGroups[name] = !this.openGroups[name]; },
    // Raw per-job rsync (--log-file) logs, grouped like runGroups but keyed on job.
    get rsyncGroups() {
      const m = {};
      for (const r of this.rsyncRuns) (m[r.job] || (m[r.job] = [])).push(r);
      return Object.keys(m).sort().map((job) => ({
        name: job,
        runs: m[job].slice().sort((a, b) => (a.date < b.date ? 1 : a.date > b.date ? -1 : 0)),
      }));
    },
    toggleRsyncGroup(name) { this.openRsyncGroups[name] = !this.openRsyncGroups[name]; },
    scrollRun() {
      this.$nextTick(() => { const el = this.$refs.runbox; if (el) el.scrollTop = el.scrollHeight; });
    },
    // Open a backup run's detail log. If the job is currently running, live-tail it
    // (poll for appended bytes) until it finishes or the modal is closed.
    async openRun(file, name, live) {
      this.stopRunTail();
      this.runKind = "run"; this.runJob = "";
      this.runFile = file; this.runName = name || ""; this.runOffset = 0; this.runText = ""; this.runTruncated = false;
      try {
        const r = await api.get("/api/logs/runs/" + encodeURIComponent(file));
        this.runText = r.text; this.runOffset = r.offset || 0; this.runTruncated = !!r.truncated;
      } catch (e) { console.error(e); }
      this.runOpen = true;
      if (live) {
        this.runLive = true;
        this.scrollRun();
        this.runTimer = setInterval(() => this.tickRunTail(), 1500);
      } else {
        this.runLive = false;
      }
    },
    async tickRunTail() {
      if (this.runTailBusy || !this.runFile) return;
      this.runTailBusy = true;
      try {
        const r = await api.get("/api/logs/runs/" + encodeURIComponent(this.runFile) + "?offset=" + this.runOffset);
        if (r.text) { this.runText += r.text; this.scrollRun(); }
        if (typeof r.offset === "number") this.runOffset = r.offset;
      } catch (e) { /* file not created yet / rotated: skip this tick */ }
      finally { this.runTailBusy = false; }
      if (!this.isRunning(this.runName)) this.stopRunTail();
    },
    stopRunTail() {
      if (this.runTimer) { clearInterval(this.runTimer); this.runTimer = null; }
      this.runLive = false;
    },
    closeRun() { this.stopRunTail(); this.runOpen = false; },
    // Static viewer for a raw rsync --log-file (reuses the run-log modal, no live tail).
    async openRsyncRun(job, file) {
      this.stopRunTail();
      this.runLive = false; this.runName = ""; this.runTruncated = false;
      this.runKind = "rsync"; this.runJob = job; this.runFile = file;
      try {
        const r = await api.get("/api/logs/rsync/" + encodeURIComponent(job) + "/" + encodeURIComponent(file));
        this.runText = r.text; this.runTruncated = !!r.truncated;
      } catch (e) { console.error(e); }
      this.runOpen = true;
    },
    // Re-fetch the currently-open log in full (used when the preview was truncated).
    async loadFullLog() {
      this.runFullLoading = true;
      try {
        const url = this.runKind === "rsync"
          ? "/api/logs/rsync/" + encodeURIComponent(this.runJob) + "/" + encodeURIComponent(this.runFile) + "?full=1"
          : "/api/logs/runs/" + encodeURIComponent(this.runFile) + "?full=1";
        const r = await api.get(url);
        this.runText = r.text;
        this.runTruncated = !!r.truncated;   // stays true only if even the full cap was exceeded
        if (this.runKind === "run" && typeof r.offset === "number") this.runOffset = r.offset;
        this.scrollRun();
      } catch (e) { this.toast("Load full log: " + e.message, "error"); }
      finally { this.runFullLoading = false; }
    },

    // ---- script editor ----------------------------------------------------
    // Pick an EXISTING script from the (fixed) scripts directory. The picker is
    // rooted at paths/scripts server-side, so the job can only reference a script
    // inside that directory - never a free-text absolute path.
    async chooseScript(field) {
      const p = await this.openPicker("script", { files: true });
      if (p) this.job[field] = p;
    },
    async openScript(field) {
      this.scriptField = field;
      this.scriptContent = "";
      // The scripts directory is fixed (root-only, set in main.conf); only the file
      // name is editable, so a script can never be written outside that directory.
      if (!this.prefs) { try { this.prefs = await api.get("/api/prefs"); } catch (e) {} }
      this.scriptDir = (this.prefs && this.prefs.paths ? this.prefs.paths.scripts : "").replace(/\/$/, "");
      const cur = this.job[field] || "";
      if (cur) {
        this.scriptName = cur.replace(/^.*\//, "");   // basename only
        try { const r = await api.get("/api/scripts?path=" + encodeURIComponent(cur)); this.scriptContent = r.content; } catch (e) {}
      } else {
        const suffix = field === "scriptAfterBackup" ? "afterbackup" : "beforebackup";
        this.scriptName = this.tsStamp() + "_" + suffix + ".sh";
      }
      this.scriptOpen = true;
    },
    tsStamp() {
      const d = new Date(), p = (n) => String(n).padStart(2, "0");
      return "" + d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
    },
    insertMntVar() { this.scriptContent += "%MNTBACKUPDIR%"; },
    copyMntVar() {
      if (navigator.clipboard) navigator.clipboard.writeText("%MNTBACKUPDIR%").then(() => this.toast("Copied to clipboard"));
      else this.toast("Clipboard unavailable", "error");
    },
    async saveScript() {
      const name = (this.scriptName || "").trim();
      if (!name || name.includes("/")) { this.toast("Enter a script file name (no '/')", "error"); return; }
      if (!this.scriptDir) { this.toast("Scripts directory not configured", "error"); return; }
      const path = this.scriptDir + "/" + name;
      try {
        await api.put("/api/scripts", { path: path, content: this.scriptContent });
        this.job[this.scriptField] = path;
        this.scriptOpen = false; this.toast("Script saved");
      } catch (e) { this.toast("Save failed: " + e.message, "error"); }
    },

    // ---- path picker (native-style file browser) --------------------------
    openPicker(mode, opts) {
      opts = opts || {};
      this.pickerMode = mode;
      this.pickerUuid = opts.uuid || "";
      this.pickerSshUuid = opts.sshUuid || "";
      this.pickerFiles = !!opts.files;
      this.pickerPath = ""; this.pickerSel = "";
      this.pickerSort = { key: "name", dir: 1 };
      this.pickerCreating = false; this.pickerNewName = "";
      this.pickerOpen = true;
      this.pickerLoad("");
      return new Promise((resolve) => { this.pickerResolve = resolve; });
    },
    // Create a subfolder in the current picker directory (local or remote SSH), then
    // reload and pre-select it. Name is restricted to the same safe set the server
    // enforces (validIdentifier), so a crafted name can't escape the confinement root.
    async pickerNewFolder() {
      const name = (this.pickerNewName || "").trim();
      if (!/^[A-Za-z0-9._-]+$/.test(name) || name === "." || name === "..") {
        this.toast("Folder name: letters, digits, . _ - only (no '/')", "error"); return;
      }
      try {
        if (this.pickerSshUuid) {
          await api.post("/api/ssh/" + encodeURIComponent(this.pickerSshUuid) + "/mkdir",
                         { path: this.pickerPath, name });
        } else {
          const body = { root: this.pickerMode, path: this.pickerPath, name };
          if (this.pickerUuid) body.uuid = this.pickerUuid;
          await api.post("/api/mkdir", body);
        }
        this.toast("Folder created");
        this.pickerCreating = false; this.pickerNewName = "";
        await this.pickerLoad(this.pickerPath);
        this.pickerSel = name;
      } catch (e) { this.toast("Create folder: " + e.message, "error"); }
    },
    async pickerLoad(path) {
      try {
        let r;
        if (this.pickerSshUuid) {
          // Remote listing over SSH — same {base,path,parent,entries} shape.
          const q = new URLSearchParams({ path: path || "" });
          r = await api.get("/api/ssh/" + encodeURIComponent(this.pickerSshUuid) + "/browse?" + q.toString());
        } else {
          const q = new URLSearchParams({ root: this.pickerMode, path: path || "" });
          if (this.pickerUuid) q.set("uuid", this.pickerUuid);
          if (this.pickerFiles) q.set("files", "1");
          r = await api.get("/api/browse?" + q.toString());
        }
        this.pickerBase = r.base; this.pickerPath = r.path; this.pickerParent = r.parent;
        this.pickerEntries = r.entries; this.pickerSel = "";
      } catch (e) { this.toast("Browse: " + e.message, "error"); }
    },
    pickerEnter(name) { this.pickerLoad(this.pickerPath.replace(/\/$/, "") + "/" + name); },
    pickerActivate(e) {
      if (e.isDir) this.pickerEnter(e.name);
      else if (this.pickerFiles) this.pickerChoose(e.name);
    },
    pickerPrimary() {
      const s = this.pickerSelEntry;
      if (this.pickerFiles) { if (s && !s.isDir) this.pickerChoose(s.name); }
      else { if (s && s.isDir) this.pickerChoose(s.name); else this.pickerChoose(""); }
    },
    pickerChoose(name) {
      const abs = name ? this.pickerPath.replace(/\/$/, "") + "/" + name : this.pickerPath;
      this.pickerOpen = false;
      if (this.pickerResolve) { this.pickerResolve(abs); this.pickerResolve = null; }
    },
    pickerCancel() { this.pickerOpen = false; if (this.pickerResolve) { this.pickerResolve(null); this.pickerResolve = null; } },

    get pickerSelEntry() { return this.pickerEntries.find((e) => e.name === this.pickerSel) || null; },
    get pickerPrimaryDisabled() {
      if (this.pickerFiles) { const s = this.pickerSelEntry; return !(s && !s.isDir); }
      return false;
    },
    get pickerSorted() {
      const arr = [...this.pickerEntries];
      const { key, dir } = this.pickerSort;
      arr.sort((a, b) => {
        if (a.isDir !== b.isDir) return a.isDir ? -1 : 1;   // folders first
        let r = 0;
        if (key === "size") r = (a.size || 0) - (b.size || 0);
        else if (key === "mtime") r = (a.mtime || 0) - (b.mtime || 0);
        else r = a.name.localeCompare(b.name);
        return r * dir;
      });
      return arr;
    },
    setSort(key) {
      if (this.pickerSort.key === key) this.pickerSort = { key, dir: this.pickerSort.dir * -1 };
      else this.pickerSort = { key, dir: 1 };
    },
    get pickerCrumbs() {
      const base = this.pickerBase || "/";
      const cur = this.pickerPath || base;
      const crumbs = [{ label: base === "/" ? "/" : (base.split("/").filter(Boolean).pop() || base), path: base }];
      if (cur !== base && cur.startsWith(base)) {
        const rest = cur.slice(base === "/" ? 1 : base.length).split("/").filter(Boolean);
        let acc = base === "/" ? "" : base;
        for (const seg of rest) { acc = acc + "/" + seg; crumbs.push({ label: seg, path: acc }); }
      }
      return crumbs;
    },
    get pickerPlaces() {
      if (this.pickerSshUuid) return [{ label: "Root", path: "/" }];
      if (this.pickerMode === "dest") return [{ label: "This disk", path: this.pickerBase }];
      if (this.pickerMode === "script") return [{ label: "Scripts", path: this.pickerBase }];
      return [
        { label: "Root", path: "/" },
        { label: "Home", path: "/root" },
        { label: "Media", path: "/media" },
        { label: "Mounts", path: "/mnt" },
        { label: "etc", path: "/etc" },
      ];
    },
    humanSize(n) {
      if (n == null) return "";
      if (n < 1024) return n + " B";
      const u = ["KB", "MB", "GB", "TB"]; let i = -1;
      do { n /= 1024; i++; } while (n >= 1024 && i < u.length - 1);
      return (n < 10 ? n.toFixed(1) : Math.round(n)) + " " + u[i];
    },
    fmtMtime(s) {
      if (!s) return "";
      const d = new Date(s * 1000);
      return d.toISOString().slice(0, 10) + " " + d.toTimeString().slice(0, 5);
    },

    // pickers wired to specific fields ----------------------------------------
    async pickSource() {
      const p = await this.openPicker("src", { files: false });
      if (p) this.folderSource = p;
    },
    async pickDest() {
      if (!this.editorMountDir) { this.toast("Mount the partition first (General tab)", "error"); return; }
      const p = await this.openPicker("dest", { uuid: this.job.partition_uuid, files: false });
      if (p) this.folderDest = this.toGeneric(p);
    },
    async pickPbsDest() {
      if (!this.editorMountDir) { this.toast("Mount the partition first (General tab)", "error"); return; }
      const p = await this.openPicker("dest", { uuid: this.job.partition_uuid, files: false });
      if (p) this.job.pbs_dest_folder = this.toGeneric(p);
    },
    async pickLuksFile() {
      const p = await this.openPicker("keyfile", { files: true });
      if (p) this.job.encLUKSFilePath = p;
    },
    toGeneric(abs) {
      if (this.editorMountDir && abs.startsWith(this.editorMountDir))
        return abs.replace(this.editorMountDir, "%MNTBACKUPDIR%");
      return abs;
    },

    async pickPbsKeyfile() {
      const p = await this.openPicker("keyfile", { files: true });
      if (p) this.pbsForm.keyfile = p;
    },
    async pickPrefPath(key) {
      const p = await this.openPicker("src", { files: false });
      if (p && this.prefs && this.prefs.paths) this.prefs.paths[key] = p;
    },
    fmtEpoch(s) {
      if (!s) return "—";
      const d = new Date(s * 1000);
      return d.toISOString().slice(0, 16).replace("T", " ");
    },
  };
}
