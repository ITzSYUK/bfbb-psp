(() => {
  "use strict";

  const I18N = {
    en: {
      title: "BFBB PSP BUILDER",
      subtitle: "PlayStation 2 (USA / PAL) → Native PSP Port",
      mode_player: "Player Mode",
      mode_dev: "Developer Mode",
      update_only_title: "Update EBOOT & Settings only",
      update_only_desc: "Keep existing HIP/HOP & FMV files untouched (saves are never modified).",
      step1_title: "Select PS2 ISO (SLUS-20680 / SLES-51968)",
      iso_placeholder: "C:\\Games\\SpongeBob BFBB (USA or Europe).iso",
      out_placeholder: "E:\\PSP\\GAME\\BFBB_PSP",
      btn_browse: "Browse…",
      btn_verify: "Verify",
      btn_scan_psp: "Scan PSP",
      step2_title: "Output Folder & Quick Menu Defaults",
      step2_desc: "Pick a PC folder or a connected PSP drive (ms0:/PSP/GAME/BFBB_PSP).",
      include_fmv: "Include FMV Cutscenes (.pmj)",
      include_fmv_desc: "Requires ffmpeg. Uncheck to build faster without video cutscenes.",
      ffmpeg_found: "ffmpeg detected — FMV cutscenes will be encoded to PSP JPEG.",
      ffmpeg_missing: "ffmpeg not found — FMVs will be skipped automatically (game remains playable).",
      qm_defaults_title: "Initial Quick Menu Settings",
      qm_defaults_hint: "Change anytime in-game with L + R + SELECT",
      lbl_fps_cap: "FPS Limit",
      lbl_draw_preset: "Draw Preset",
      lbl_adaptive: "Adaptive DD",
      lbl_rocket_btn: "Rocket Btn",
      lbl_rocket_y: "Rocket Y",
      lbl_stick: "Stick Curve",
      lbl_draw_dist: "Draw Distance",
      lbl_overlay: "FPS Overlay",
      lbl_corner: "Overlay Pos",
      lbl_game_lang: "Game Language",
      lbl_edram: "eDRAM Mode",
      lbl_archive_preset: "Archive Preset",
      lbl_custom_archives: "Custom Archive Subset (optional)",
      opt_on: "ON",
      opt_off: "OFF",
      opt_normal: "NORMAL",
      opt_inverted: "INVERTED",
      opt_soft: "SOFT (SNEAK)",
      opt_linear: "LINEAR",
      dev_badge: "DEVELOPER OPTIONS",
      dev_toggle_desc: "Optional diagnostics logs, profiling, eDRAM override, and converter presets.",
      dev_hint: "Hidden & stripped cleanly in Player Mode",
      dev_diag_desc: "Enable diagnostic.log + frames.csv",
      dev_csv_off_desc: "Disable frames.csv only",
      dev_tb_off_desc: "Disable 3-buffer eDRAM ring (ON by default)",
      dev_rp_desc: "Detailed render profiler",
      dev_fx_desc: "Per-frame FX & portal counters",
      dev_det_desc: "Double-convert check (slower)",
      dev_force_reconvert_title: "Force re-convert all files",
      dev_force_reconvert_desc: "Ignore cached archives & FMVs in output folder",
      dev_strip_desc: "Strip audio banks (test only)",
      dev_merge_desc: "Experimental JSP peer merge",
      step3_title: "Build PSP Port",
      step3_desc: "Ready to convert all 114 archives + FMVs and bundle EBOOT.PBP.",
      step3_desc_update: "Ready to update EBOOT.PBP and settings in the existing folder.",
      btn_build: "Build PSP Port",
      btn_update: "Update EBOOT & Settings",
      btn_cancel: "Cancel",
      btn_cancelling: "Cancelling…",
      log_toggle: "Show build log",
      done_title: "Ready to play on PSP!",
      done_title_update: "EBOOT & settings updated!",
      done_copy_tip: "If not written directly to your Memory Stick, copy the output folder to ms0:/PSP/GAME/BFBB_PSP/ and launch from XMB (enable ARK “Use Extra Memory”).",
      btn_open_folder: "Open Folder",
      footer_legal: "Bring your own PS2 ISO (USA SLUS-20680 or Europe PAL SLES-51968)",
      footer_hotkey: "Quick Menu in-game:",
      no_psp_drives: "No removable/PSP drives detected — you can browse any folder manually.",
      psp_tag: "PSP",
      free_suffix: "free",
      low_space_warn: "low space (<1.2 GiB)",
      iso_valid_fmt: "✓ Valid PS2 {region} ISO ({serial}) — {arch}/{expArch} HIP/HOP · {fmv}/{expFmv} FMV · {size}",
      err_empty_path: "Please select a PS2 ISO file.",
      err_not_found: "File not found.",
      err_wrong_platform_gc: "This is a GameCube image ({serial}), not a supported PS2 ISO (SLUS-20680 / SLES-51968).",
      err_wrong_region: "Unsupported PS2 region ({serial}). Supported releases: USA (SLUS-20680) and Europe PAL (SLES-51968).",
      err_wrong_game: "Unexpected PS2 serial ({serial}). Please select SpongeBob BFBB PS2 (SLUS-20680 or SLES-51968).",
      err_invalid_iso: "Not a valid ISO9660 disc image.",
      err_missing_system_cnf: "Could not find PS2 SYSTEM.CNF inside ISO.",
      err_incomplete_iso: "ISO is missing required BFBB archives or SB.INI.",
      err_out_required: "Please choose an output folder first.",
      err_missing_eboot: "You downloaded the source code without EBOOT.PBP — download the ready-to-use archive from GitHub Releases (https://github.com/ITzSYUK/bfbb-psp/releases) or build EBOOT.PBP from source.",
      err_output_drive_disconnected: "Output drive / PSP Memory Stick was disconnected during the build. Conversion stopped.",
      err_iso_disconnected: "Source PS2 ISO drive became unavailable during the build. Conversion stopped.",
      err_disk_full: "Not enough free space on the destination drive. Free up space and try again.",
      stage_validate: "VERIFY",
      stage_verify: "VERIFY",
      stage_convert: "HIP/HOP",
      stage_fmv: "FMV",
      stage_copy: "EBOOT",
      stage_configs: "CONFIG",
      stage_done: "DONE",
      stage_cancelling: "CANCELLING",
      stage_cancelled: "CANCELLED",
      stage_error: "ERROR",
      summary_full: "Converted {arch} archive(s) & {fmv} FMV video(s) in {sec}s · Configs: {cfg}",
      summary_cached_note: "Reused from cache: {arch} archive(s), {fmv} FMV(s)",
      summary_update: "Updated EBOOT.PBP & {cfg} config file(s) in {sec}s",
      diag_off_note: "Player Mode (no diagnostic logs)",
      diag_on_note: "Diagnostics ON (diagnostics.txt)",
      eta_fmt: "ETA {sec}s",
      eboot_ok: "EBOOT: OK",
      eboot_missing: "EBOOT: MISSING",
      eboot_tip_ok: "Prebuilt EBOOT.PBP found and ready to copy to PSP",
      eboot_tip_missing: "Source code without EBOOT.PBP — download the ready-to-use archive from GitHub Releases or build from source",
      fmv_ok: "FMV: ffmpeg OK",
      fmv_missing: "FMV: no ffmpeg",
      fmv_tip_ok: "ffmpeg detected — FMV cutscenes can be encoded",
      fmv_tip_missing: "ffmpeg not found — FMV cutscenes will be skipped",
    },
    ru: {
      title: "BFBB PSP BUILDER",
      subtitle: "PlayStation 2 (USA / PAL) → Нативный порт PSP",
      mode_player: "Режим игрока",
      mode_dev: "Режим разработчика",
      update_only_title: "Обновить только EBOOT и настройки",
      update_only_desc: "Не переконвертировать HIP/HOP и FMV (сохранения не затрагиваются).",
      step1_title: "Выберите образ PS2 (SLUS-20680 / SLES-51968)",
      iso_placeholder: "C:\\Games\\SpongeBob BFBB (USA или Europe).iso",
      out_placeholder: "E:\\PSP\\GAME\\BFBB_PSP",
      btn_browse: "Обзор…",
      btn_verify: "Проверить",
      btn_scan_psp: "Найти PSP",
      step2_title: "Папка вывода и настройки Quick Menu",
      step2_desc: "Выберите папку на ПК или подключённую PSP (ms0:/PSP/GAME/BFBB_PSP).",
      include_fmv: "Включить видеоролики FMV (.pmj)",
      include_fmv_desc: "Требуется ffmpeg. Снимите галочку для быстрой сборки без роликов.",
      ffmpeg_found: "ffmpeg найден — видеоролики FMV будут перекодированы под аппаратный JPEG PSP.",
      ffmpeg_missing: "ffmpeg не найден — ролики FMV будут пропущены (игра полностью проходима).",
      qm_defaults_title: "Начальные настройки Quick Menu",
      qm_defaults_hint: "Меняются в любой момент в игре: L + R + SELECT",
      lbl_fps_cap: "Лимит FPS",
      lbl_draw_preset: "Пресет дальности",
      lbl_adaptive: "Адаптивная DD",
      lbl_rocket_btn: "Кнопка ракеты",
      lbl_rocket_y: "Ось Y ракеты",
      lbl_stick: "Кривая стика",
      lbl_draw_dist: "Дальность прорисовки",
      lbl_overlay: "FPS-оверлей",
      lbl_corner: "Позиция оверлея",
      lbl_game_lang: "Язык игры",
      lbl_edram: "Режим eDRAM",
      lbl_archive_preset: "Набор архивов",
      lbl_custom_archives: "Свой список архивов (необязательно)",
      opt_on: "ВКЛ",
      opt_off: "ВЫКЛ",
      opt_normal: "ОБЫЧНАЯ",
      opt_inverted: "ИНВЕРСИЯ",
      opt_soft: "ПЛАВНАЯ (SNEAK)",
      opt_linear: "ЛИНЕЙНАЯ",
      dev_badge: "ОПЦИИ РАЗРАБОТЧИКА",
      dev_toggle_desc: "Логи диагностики, профайлер, ручной eDRAM и выбор наборов архивов.",
      dev_hint: "Скрыты и автоматически очищаются в режиме игрока",
      dev_diag_desc: "Включить diagnostic.log + frames.csv",
      dev_csv_off_desc: "Отключить только frames.csv",
      dev_tb_off_desc: "Отключить тройную буферизацию (по умолчанию ВКЛ)",
      dev_rp_desc: "Подробный профайлер рендера",
      dev_fx_desc: "Счётчики эффектов и порталов",
      dev_det_desc: "Двойная проверка детерминизма",
      dev_force_reconvert_title: "Переконвертировать все файлы заново",
      dev_force_reconvert_desc: "Игнорировать кэш готовых архивов и FMV в папке",
      dev_strip_desc: "Убрать звук (только для тестов)",
      dev_merge_desc: "Экспериментальный merge JSP",
      step3_title: "Сборка PSP-порта",
      step3_desc: "Готово к конвертации всех 114 архивов, FMV и упаковке EBOOT.PBP.",
      step3_desc_update: "Готово к обновлению EBOOT.PBP и конфигов в выбранной папке.",
      btn_build: "Собрать порт PSP",
      btn_update: "Обновить EBOOT и настройки",
      btn_cancel: "Отмена",
      btn_cancelling: "Отмена…",
      log_toggle: "Показать лог сборки",
      done_title: "Готово к запуску на PSP!",
      done_title_update: "EBOOT и настройки обновлены!",
      done_copy_tip: "Если папка сохранена не на карту памяти, скопируйте её в ms0:/PSP/GAME/BFBB_PSP/ и запустите из XMB (включите «Use Extra Memory» в ARK).",
      btn_open_folder: "Открыть папку",
      footer_legal: "Нужен собственный образ PS2 (USA SLUS-20680 или Europe PAL SLES-51968)",
      footer_hotkey: "Quick Menu в игре:",
      no_psp_drives: "Съёмные диски / PSP не найдены — выберите папку вручную.",
      psp_tag: "PSP",
      free_suffix: "свободно",
      low_space_warn: "мало места (<1.2 ГиБ)",
      iso_valid_fmt: "✓ Образ PS2 {region} корректен ({serial}) — {arch}/{expArch} HIP/HOP · {fmv}/{expFmv} FMV · {size}",
      err_empty_path: "Выберите файл образа PS2 ISO.",
      err_not_found: "Файл не найден.",
      err_wrong_platform_gc: "Это образ GameCube ({serial}), а нужен образ PS2 (SLUS-20680 или SLES-51968).",
      err_wrong_region: "Неподдерживаемый регион PS2 ({serial}). Поддерживаются USA (SLUS-20680) и Europe PAL (SLES-51968).",
      err_wrong_game: "Неожиданный код PS2 ({serial}). Выберите SpongeBob BFBB PS2 (SLUS-20680 или SLES-51968).",
      err_invalid_iso: "Файл не является корректным образом ISO9660.",
      err_missing_system_cnf: "Не найден SYSTEM.CNF внутри образа PS2.",
      err_incomplete_iso: "В образе отсутствуют обязательные архивы BFBB или SB.INI.",
      err_out_required: "Сначала выберите папку вывода.",
      err_missing_eboot: "Вы скачали исходники без EBOOT.PBP — скачайте готовый архив из GitHub Releases (https://github.com/ITzSYUK/bfbb-psp/releases) или соберите EBOOT.PBP из исходников.",
      err_output_drive_disconnected: "Целевой диск / карта памяти PSP отключились во время сборки. Конвертация остановлена.",
      err_iso_disconnected: "Диск с исходным образом PS2 ISO стал недоступен во время сборки. Конвертация остановлена.",
      err_disk_full: "Недостаточно свободного места на целевом диске. Освободите место и попробуйте снова.",
      stage_validate: "ПРОВЕРКА",
      stage_verify: "ПРОВЕРКА",
      stage_convert: "HIP/HOP",
      stage_fmv: "FMV",
      stage_copy: "EBOOT",
      stage_configs: "КОНФИГ",
      stage_done: "ГОТОВО",
      stage_cancelling: "ОТМЕНА",
      stage_cancelled: "ОТМЕНЕНО",
      stage_error: "ОШИБКА",
      summary_full: "Конвертировано архивов: {arch}, FMV: {fmv} за {sec}с · Конфигов: {cfg}",
      summary_cached_note: "Из кэша (без повторной работы): архивов {arch}, FMV {fmv}",
      summary_update: "Обновлён EBOOT.PBP и конфигов: {cfg} за {sec}с",
      diag_off_note: "Режим игрока (без логов)",
      diag_on_note: "Диагностика ВКЛ (diagnostics.txt)",
      eta_fmt: "ост. ~{sec}с",
      eboot_ok: "EBOOT: OK",
      eboot_missing: "EBOOT: НЕТ",
      eboot_tip_ok: "Готовый файл игры EBOOT.PBP найден и будет скопирован на PSP",
      eboot_tip_missing: "Исходники без EBOOT.PBP — скачайте готовый архив из GitHub Releases или соберите EBOOT.PBP из исходников",
      fmv_ok: "FMV: ffmpeg OK",
      fmv_missing: "FMV: нет ffmpeg",
      fmv_tip_ok: "Найден ffmpeg — видеоролики FMV будут перекодированы для PSP",
      fmv_tip_missing: "ffmpeg не найден — видеоролики будут пропущены",
    }
  };

  const PRESET_DIST = {
    low: 60,
    medium: 90,
    high: 120,
    highp: 150,
    ultra: 190,
    ultrap: 230,
    original: 0,
  };

  const CSRF = document.querySelector('meta[name="bfbb-token"]')?.content || "";
  const $ = (id) => document.getElementById(id);

  let lang = localStorage.getItem("bfbb_lang") || ((navigator.language || "").toLowerCase().startsWith("ru") ? "ru" : "en");
  if (!I18N[lang]) lang = "en";
  let lastIsoResult = null;
  let lastInfo = null;
  let lastDrives = [];
  let lastDoneDir = "";
  let lastBuildError = null;
  let lastProgressState = null;
  let eventSource = null;

  function t(key, vars = {}) {
    const dict = I18N[lang] || I18N.en;
    let s = dict[key] ?? I18N.en[key] ?? key;
    for (const [k, v] of Object.entries(vars)) {
      s = s.replaceAll(`{${k}}`, String(v));
    }
    return s;
  }

  function formatBytes(bytes) {
    if (!bytes) return "0 B";
    const gib = bytes / (1024 ** 3);
    if (gib >= 1) return `${gib.toFixed(2)} GiB`;
    return `${(bytes / (1024 ** 2)).toFixed(0)} MiB`;
  }

  function adaptiveMinFor(maxDist) {
    if (maxDist < 40) return 0;
    let drop = Math.floor((maxDist * 0.20 + 2.5) / 5) * 5;
    if (drop < 20) drop = 20;
    return Math.max(40, Math.round(maxDist) - drop);
  }

  function applyLang(nextLang) {
    lang = I18N[nextLang] ? nextLang : "en";
    localStorage.setItem("bfbb_lang", lang);
    document.documentElement.lang = lang;
    document.querySelectorAll("[data-lang]").forEach((btn) => {
      btn.classList.toggle("active", btn.dataset.lang === lang);
    });
    document.querySelectorAll("[data-i18n]").forEach((el) => {
      el.textContent = t(el.dataset.i18n);
    });
    document.querySelectorAll("[data-i18n-placeholder]").forEach((el) => {
      el.placeholder = t(el.dataset.i18nPlaceholder);
    });
    syncModeUI();
    renderInfoBadges();
    renderIsoStatus();
    renderDrives();
    renderSlider();
    renderBuildError();
    if (lastProgressState) applyProgress(lastProgressState);
  }

  function renderBuildError() {
    const errBox = $("build-error");
    if (!lastBuildError) {
      errBox.classList.add("hidden");
      return;
    }
    const key = lastBuildError.code ? `err_${lastBuildError.code}` : null;
    if (key && I18N[lang][key]) {
      errBox.textContent = t(key);
    } else {
      errBox.textContent = lastBuildError.message || "Build failed.";
    }
    errBox.classList.remove("hidden");
  }

  async function apiGet(path) {
    const res = await fetch(path, { cache: "no-store" });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    return res.json();
  }

  async function apiPost(path, body = {}) {
    const res = await fetch(path, {
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        "X-BFBB-Token": CSRF,
      },
      body: JSON.stringify(body),
    });
    const data = await res.json().catch(() => ({}));
    if (!res.ok) throw new Error(data.error || `HTTP ${res.status}`);
    return data;
  }

  function syncModeUI() {
    const dev = $("dev-mode-toggle").checked;
    const upd = $("update-only-toggle").checked;
    $("dev-panel").classList.toggle("hidden", !dev);
    $("step-iso-card").classList.toggle("disabled", upd);
    $("fmv-row").classList.toggle("hidden", upd);
    $("btn-build").textContent = t(upd ? "btn_update" : "btn_build");
    $("step3-desc").textContent = t(upd ? "step3_desc_update" : "step3_desc");
  }

  function renderInfoBadges() {
    if (!lastInfo) return;
    const eEl = $("badge-eboot");
    eEl.textContent = t(lastInfo.eboot_available ? "eboot_ok" : "eboot_missing");
    eEl.title = t(lastInfo.eboot_available ? "eboot_tip_ok" : "eboot_tip_missing");
    eEl.className = `env-badge ${lastInfo.eboot_available ? "ok" : "bad"}`;

    const fEl = $("badge-ffmpeg");
    fEl.textContent = t(lastInfo.ffmpeg_available ? "fmv_ok" : "fmv_missing");
    fEl.title = t(lastInfo.ffmpeg_available ? "fmv_tip_ok" : "fmv_tip_missing");
    fEl.className = `env-badge ${lastInfo.ffmpeg_available ? "ok" : "warn"}`;

    $("fmv-hint").textContent = t(lastInfo.ffmpeg_available ? "ffmpeg_found" : "ffmpeg_missing");
  }

  function renderIsoStatus() {
    const box = $("iso-status");
    if (!lastIsoResult) {
      box.classList.add("hidden");
      return;
    }
    box.classList.remove("hidden", "ok", "error");
    if (lastIsoResult.valid) {
      box.classList.add("ok");
      box.textContent = t("iso_valid_fmt", {
        region: lastIsoResult.region_label || "USA (NTSC)",
        serial: lastIsoResult.serial,
        arch: lastIsoResult.archive_count,
        expArch: lastIsoResult.expected_archives,
        fmv: lastIsoResult.fmv_count,
        expFmv: lastIsoResult.expected_fmvs,
        size: formatBytes(lastIsoResult.file_size),
      });
    } else {
      box.classList.add("error");
      const code = lastIsoResult.error_code;
      const key = code ? `err_${code}` : null;
      if (key && I18N[lang][key]) {
        box.textContent = t(key, { serial: lastIsoResult.serial || "?" });
      } else {
        box.textContent = lastIsoResult.error || t("err_invalid_iso");
      }
    }
  }

  function renderSlider() {
    const preset = $("qm-draw-preset").value;
    const adaptive = $("qm-adaptive").value === "on";
    const slider = $("qm-draw-dist");
    const isOrig = preset === "original";
    slider.disabled = isOrig;

    const fillMin = $("dd-fill-min");
    const fillMain = $("dd-fill-main");
    fillMain.classList.toggle("original", isOrig);

    if (isOrig) {
      $("dd-readout").textContent = "ORIGINAL";
      fillMin.style.width = "0%";
      fillMain.style.left = "2px";
      return;
    }

    const dist = Number(slider.value);
    const span = 210; // 250 - 40
    const pctMax = Math.max(2, Math.min(100, ((dist - 40) / span) * 100));

    if (adaptive) {
      const dmin = adaptiveMinFor(dist);
      const pctMin = Math.max(0, Math.min(100, ((dmin - 40) / span) * 100));
      fillMin.style.width = `${pctMin.toFixed(2)}%`;
      fillMain.style.left = `calc(${pctMin.toFixed(2)}% + 2px)`;
      fillMain.style.width = `${Math.max(1, pctMax - pctMin).toFixed(2)}%`;
      $("dd-readout").textContent = `${dmin}–${dist}m`;
    } else {
      fillMin.style.width = "0%";
      fillMain.style.left = "2px";
      fillMain.style.width = `calc(${pctMax.toFixed(2)}% - 4px)`;
      $("dd-readout").textContent = `${dist}m`;
    }
  }

  function syncPresetFromSlider() {
    const val = Number($("qm-draw-dist").value);
    const match = Object.entries(PRESET_DIST).find(([, d]) => d === val);
    if (match) $("qm-draw-preset").value = match[0];
    renderSlider();
  }

  async function inspectIsoPath() {
    const p = $("iso-path").value.trim();
    if (!p) {
      lastIsoResult = { valid: false, error_code: "empty_path" };
      renderIsoStatus();
      return;
    }
    try {
      lastIsoResult = await apiPost("/api/inspect-iso", { path: p });
    } catch (err) {
      lastIsoResult = { valid: false, error: err.message };
    }
    renderIsoStatus();
  }

  function renderDrives() {
    const wrap = $("drives-list");
    wrap.innerHTML = "";
    if (!lastDrives.length) {
      const span = document.createElement("span");
      span.className = "drive-empty";
      span.textContent = t("no_psp_drives");
      wrap.appendChild(span);
      return;
    }
    for (const d of lastDrives) {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = `drive-chip ${d.is_psp ? "psp" : ""} ${d.low_space ? "low" : ""}`;
      const label = d.label ? `${d.mount} (${d.label})` : d.mount;
      const pspPrefix = d.is_psp ? `${t("psp_tag")} · ` : "";
      const lowNote = d.low_space ? ` · ${t("low_space_warn")}` : "";
      btn.innerHTML = `<span>${pspPrefix}${label}</span><small>${formatBytes(d.free_bytes)} ${t("free_suffix")}${lowNote}</small>`;
      btn.addEventListener("click", () => {
        $("out-path").value = d.suggested_path;
      });
      wrap.appendChild(btn);
      if (!$("out-path").value.trim() && d.is_psp) {
        $("out-path").value = d.suggested_path;
      }
    }
  }

  async function refreshDrives() {
    try {
      const data = await apiGet("/api/drives");
      lastDrives = data.drives || [];
      renderDrives();
    } catch {
      lastDrives = [];
      $("drives-list").innerHTML = "";
    }
  }

  function applyProgress(st) {
    lastProgressState = st;
    const running = Boolean(st.running);
    const cancelling = Boolean(st.cancelling);
    $("btn-build").disabled = running;
    const cancelBtn = $("btn-cancel");
    cancelBtn.classList.toggle("hidden", !running);
    cancelBtn.disabled = cancelling;
    cancelBtn.textContent = t(cancelling ? "btn_cancelling" : "btn_cancel");

    if (st.status === "idle") return;

    $("progress-wrap").classList.remove("hidden");
    const stageKey = `stage_${st.stage || "validate"}`;
    $("stage-label").textContent = t(stageKey);
    $("prog-file").textContent = st.current_file || "";
    $("prog-pct").textContent = `${Math.round(st.progress || 0)}%`;
    $("progress-fill").style.width = `${Math.max(0, Math.min(100, st.progress || 0))}%`;
    $("prog-count").textContent = st.total_count > 0 ? `${st.done_count}/${st.total_count}` : "";
    $("prog-eta").textContent = (running && st.eta_seconds != null && st.eta_seconds > 0)
      ? t("eta_fmt", { sec: st.eta_seconds })
      : "";

    const logEl = $("build-log");
    logEl.textContent = (st.logs || []).join("\n");
    logEl.scrollTop = logEl.scrollHeight;

    if (st.status === "error") {
      lastBuildError = { code: st.error_code || null, message: st.error || "Build failed." };
      renderBuildError();
      $("done-card").classList.add("hidden");
    } else {
      lastBuildError = null;
      renderBuildError();
    }

    if (st.status === "done" && st.summary) {
      const s = st.summary;
      lastDoneDir = s.output_dir || "";
      $("done-card").classList.remove("hidden");
      $("done-title").textContent = t(s.update_only ? "done_title_update" : "done_title");
      const diagNote = s.diagnostics_enabled ? t("diag_on_note") : t("diag_off_note");
      const base = s.update_only
        ? t("summary_update", { cfg: (s.configs_written || []).length, sec: s.elapsed_seconds })
        : t("summary_full", {
            arch: s.archives_converted,
            fmv: s.fmvs_converted,
            cfg: (s.configs_written || []).length,
            sec: s.elapsed_seconds,
          });
      const cacheNote =
        !s.update_only && ((s.archives_cached || 0) > 0 || (s.fmvs_cached || 0) > 0)
          ? ` · ${t("summary_cached_note", { arch: s.archives_cached || 0, fmv: s.fmvs_cached || 0 })}`
          : "";
      $("done-summary").textContent = `${base}${cacheNote} · ${diagNote}`;
    } else if (running) {
      $("done-card").classList.add("hidden");
    }
  }

  function startSSE() {
    if (eventSource) eventSource.close();
    eventSource = new EventSource("/api/events");
    eventSource.onmessage = (ev) => {
      try {
        applyProgress(JSON.parse(ev.data));
      } catch {
        // ignore malformed keepalive
      }
    };
  }

  async function onBuildClick() {
    const outPath = $("out-path").value.trim();
    const updateOnly = $("update-only-toggle").checked;
    const devMode = $("dev-mode-toggle").checked;

    if (!outPath) {
      lastBuildError = { code: "out_required", message: "" };
      renderBuildError();
      return;
    }
    if (!updateOnly && !$("iso-path").value.trim()) {
      lastBuildError = { code: "empty_path", message: "" };
      renderBuildError();
      return;
    }
    if (lastInfo && !lastInfo.eboot_available) {
      lastBuildError = { code: "missing_eboot", message: "" };
      renderBuildError();
      return;
    }
    lastBuildError = null;
    renderBuildError();

    const drawPreset = $("qm-draw-preset").value;
    const payload = {
      iso_path: $("iso-path").value.trim(),
      output_dir: outPath,
      update_only: updateOnly,
      include_fmv: $("include-fmv").checked,
      dev_mode: devMode,
      quickmenu: {
        fps_cap: Number($("qm-fps-cap").value),
        draw_preset: drawPreset,
        draw_original: drawPreset === "original",
        draw_distance: drawPreset === "original" ? 0 : Number($("qm-draw-dist").value),
        adaptive: $("qm-adaptive").value === "on",
        rocket_btn: $("qm-rocket-btn").value,
        rocket_y: $("qm-rocket-y").value,
        stick: $("qm-stick").value,
        overlay: $("qm-overlay").value,
        corner: $("qm-corner").value,
        language: $("qm-language").value,
      },
      dev_options: {
        diagnostics: $("dev-diagnostics").checked,
        frames_csv_off: $("dev-frames-csv-off").checked,
        edram_mode: $("dev-edram").value,
        triple_buffer_off: $("dev-triple-buffer-off").checked,
        render_profile: $("dev-render-profile").checked,
        frame_effects: $("dev-frame-effects").checked,
        verify_determinism: $("dev-verify-det").checked,
        force_reconvert: $("dev-force-reconvert").checked,
        strip_sram: $("dev-strip-sram").checked,
        merge_jsp: $("dev-merge-jsp").checked,
        preset: $("dev-preset").value,
        custom_archives: $("dev-custom-archives").value.trim(),
      },
    };

    try {
      const snap = await apiPost("/api/build", payload);
      applyProgress(snap);
    } catch (err) {
      lastBuildError = { code: null, message: err.message };
      renderBuildError();
    }
  }

  // Wire events
  document.querySelectorAll("[data-lang]").forEach((btn) => {
    btn.addEventListener("click", () => applyLang(btn.dataset.lang));
  });
  $("dev-mode-toggle").addEventListener("change", syncModeUI);
  $("update-only-toggle").addEventListener("change", syncModeUI);

  $("qm-draw-preset").addEventListener("change", () => {
    const p = $("qm-draw-preset").value;
    if (PRESET_DIST[p] > 0) $("qm-draw-dist").value = String(PRESET_DIST[p]);
    renderSlider();
  });
  $("qm-adaptive").addEventListener("change", renderSlider);
  $("qm-draw-dist").addEventListener("input", syncPresetFromSlider);

  $("btn-pick-iso").addEventListener("click", async () => {
    try {
      const res = await apiPost("/api/pick-iso", { initial_dir: $("iso-path").value.trim() });
      if (res.path) {
        $("iso-path").value = res.path;
        await inspectIsoPath();
      }
    } catch (err) {
      $("build-error").textContent = err.message;
      $("build-error").classList.remove("hidden");
    }
  });
  $("btn-inspect-iso").addEventListener("click", inspectIsoPath);
  $("iso-path").addEventListener("change", inspectIsoPath);

  $("btn-pick-dir").addEventListener("click", async () => {
    try {
      const res = await apiPost("/api/pick-dir", { initial_dir: $("out-path").value.trim() });
      if (res.path) $("out-path").value = res.path;
    } catch (err) {
      $("build-error").textContent = err.message;
      $("build-error").classList.remove("hidden");
    }
  });
  $("btn-refresh-drives").addEventListener("click", refreshDrives);
  $("btn-build").addEventListener("click", onBuildClick);
  $("btn-cancel").addEventListener("click", async () => {
    const btn = $("btn-cancel");
    btn.disabled = true;
    btn.textContent = t("btn_cancelling");
    try {
      await apiPost("/api/cancel");
    } catch {
      btn.disabled = false;
      btn.textContent = t("btn_cancel");
    }
  });
  $("btn-open-folder").addEventListener("click", async () => {
    if (lastDoneDir) {
      try { await apiPost("/api/open-folder", { path: lastDoneDir }); } catch { /* ignore */ }
    }
  });

  // Boot
  applyLang(lang);
  apiGet("/api/info").then((info) => {
    lastInfo = info;
    renderInfoBadges();
  }).catch(() => {});
  refreshDrives();
  startSSE();
})();
