"use strict";

(() => {
  const {t, panel, el, icon, button, link, size, progress, history, header, error} = UI;
  const repo = "luka-dev/mib2q-carplay-rgi";
  let invitation = location.hash.slice(1);
  if (invitation) window.history.replaceState(null, "", location.pathname);
  let token, state, poll, upload, file, loading, percent = 0;
  let rateLimited = false, catalogError = false;
  let mode = "pair", manualCode = "", releases, releaseIndex = 0;

  // A session lives only in this tab. The only cross-origin call below uses a
  // separate request with no credentials, referrer or session header.
  async function local(endpoint, data) {
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 12000);
    try {
      const headers = token ? {"X-Session": token} : {};
      const options = {headers, mode: "same-origin", credentials: "omit", redirect: "error",
        cache: "no-store", signal: controller.signal};
      if (data) {
        headers["Content-Type"] = "application/json";
        options.method = "POST";
        options.body = JSON.stringify(data);
      }
      const result = await fetch("/api/" + endpoint, options);
      if (!result.ok) throw new Error((await result.json()).error);
      return endpoint === "sample" ? await result.blob() : await result.json();
    } finally {
      clearTimeout(timeout);
    }
  }

  function finish(outcome) {
    clearTimeout(poll);
    mode = outcome;
    token = state = file = upload = releases = null;
    error();
    render();
  }

  async function readState() {
    if (mode !== "approve" && mode !== "ready") return;
    try {
      const next = await local("state");
      if (mode !== "approve" && mode !== "ready") return;
      if (!["approve", "ready"].includes(next.phase)) return finish("closed");
      const changed = next.phase !== mode || next.readonly !== state.readonly;
      mode = next.phase;
      state = next;
      if (changed) render();
      poll = setTimeout(readState, mode === "approve" ? 1000 : 4000);
    } catch {
      if (mode === "approve" || mode === "ready") finish("closed");
    }
  }

  async function pair() {
    if (mode !== "pair") return;
    mode = "pairing";
    error();
    render();
    try {
      const response = await local("pair", {code: invitation || manualCode});
      token = response.token;
      state = {code: response.code};
      invitation = manualCode = "";
      mode = "approve";
      render();
      readState();
    } catch (reason) {
      mode = "pair";
      invitation = "";
      render();
      error(reason.message === "Invalid code" ? t("badCode") :
        t("failedConnection"));
    }
  }

  async function cancel() {
    if (!token || mode === "cancelling") return;
    clearTimeout(poll);
    mode = "cancelling";
    if (upload) upload.abort();
    render();
    try {
      await local("cancel", {});
      finish("cancelled");
    } catch {
      finish("closed");
    }
  }

  function choose(candidate) {
    if (mode !== "ready" || state.readonly) return;
    file = null;
    error();
    if (!candidate || !/\.zip$/i.test(candidate.name) || !candidate.size || candidate.size > state.limit) {
      error(t("sizeLimit") + size(state.limit) + ".");
    } else {
      file = candidate;
    }
    render();
  }

  function send() {
    if (mode !== "ready" || state.readonly || !file || !file.size || file.size > state.limit) return;
    clearTimeout(poll);
    mode = "sending";
    percent = 0;
    error();
    render();
    const xhr = upload = new XMLHttpRequest();
    xhr.open("POST", "/api/upload");
    xhr.timeout = 90000;
    xhr.responseType = "json";
    xhr.setRequestHeader("X-Session", token);
    xhr.setRequestHeader("Content-Type", "application/octet-stream");
    xhr.upload.onprogress = event => {
      if (mode !== "sending") return;
      percent = Math.floor(100 * event.loaded / file.size);
      panel.querySelector(".meter").replaceWith(meter());
    };
    xhr.onload = () => {
      if (mode !== "sending") return;
      finish(xhr.status === 200 && xhr.response?.received === true ? "sent" : "unknown");
    };
    xhr.onerror = xhr.ontimeout = () => {
      if (mode === "sending") finish("unknown");
    };
    // Send the original File/Blob, never a path, filename, form or base64 buffer.
    xhr.send(file);
  }

  function catalog(data) {
    const rows = [];
    for (const release of data) {
      const tag = release.tag_name;
      if (release.draft || release.prerelease || typeof tag !== "string" ||
          !/^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$/.test(tag)) continue;
      for (const asset of release.assets) {
        if (!/^install_[A-Za-z0-9._-]+\.zip$/i.test(asset.name) || asset.state !== "uploaded" ||
            !Number.isSafeInteger(asset.size) || asset.size <= 0) continue;
        const url = "https://github.com/" + repo + "/releases/download/" + tag + "/" + asset.name;
        if (asset.browser_download_url !== url) continue;
        rows.push({tag, url, name: asset.name, size: asset.size, notes: release.body || ""});
      }
    }
    return rows;
  }

  async function load(kind) {
    if (mode !== "ready" || loading || state.readonly) return;
    const sample = kind === "sample";
    if (sample && !state.sample) return;
    if (!sample) catalogError = rateLimited = false;
    loading = kind;
    error();
    render();
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 18000);
    try {
      if (sample) {
        const bytes = await local("sample");
        if (mode === "ready") choose(new File([bytes], "install_sample.zip", {type: "application/zip"}));
      } else {
        const response = await fetch("https://api.github.com/repos/" + repo + "/releases?per_page=30", {
          credentials: "omit", cache: "no-store", redirect: "error", referrerPolicy: "no-referrer",
          signal: controller.signal
        });
        rateLimited = [403, 429].includes(response.status);
        if (!response.ok) throw new Error();
        const rows = catalog(await response.json());
        if (mode !== "ready") return;
        releases = rows;
        releaseIndex = 0;
      }
    } catch {
      if (mode === "ready" && sample) error(t("noSample"));
      else if (mode === "ready") { catalogError = true; releases = null; }
    } finally {
      clearTimeout(timeout);
      loading = null;
      if (mode === "ready") render();
    }
  }

  const note = text => el("p", "", text);
  const title = text => el("h1", "", text);
  const close = () => button(t("endSession"), cancel, "subtle");
  const meter = () => progress(t("sending"), percent);

  function pairing() {
    const input = el("input", "pin");
    input.type = "text";
    input.inputMode = "numeric";
    input.pattern = "[0-9]{6}";
    input.maxLength = 6;
    input.autocomplete = "off";
    input.required = true;
    input.value = manualCode;
    input.addEventListener("input", () => { manualCode = input.value; });
    const submit = el("button", "primary", icon("wifi"), mode === "pairing" ?
      t("connecting") : t("connect"));
    submit.disabled = mode === "pairing";
    const form = el("form", "stack", icon("phone"), title(t("pairTitle")),
      note(invitation ? t("invitationHint") :
        t("codeHint")),
      invitation ? null : el("label", "", t("pin"), input), submit);
    form.addEventListener("submit", event => {
      event.preventDefault();
      pair();
    });
    return form;
  }

  function releaseList() {
    if (!releases.length) return note(t("emptyCatalog"));
    const select = el("select", "");
    for (const row of releases) select.append(el("option", "", row.name + " · " + size(row.size)));
    select.selectedIndex = releaseIndex;
    select.addEventListener("change", () => {
      releaseIndex = select.selectedIndex;
      render();
      panel.querySelector("select").focus();
    });
    const row = releases[releaseIndex];
    const notes = el("details", "", el("summary", "", t("changesIn") + row.tag),
      el("p", "notes", row.notes || t("noNotes")));
    return el("div", "stack",
      el("label", "", t("releaseFile"), select), notes,
      el("p", "warning", t("legacyRelease")),
      link(t("download"), row.url),
      note(t("saveHint")));
  }

  function selectFile() {
    const picker = el("input", "picker");
    picker.type = "file";
    picker.accept = ".zip,application/zip";
    picker.disabled = !!loading;
    picker.addEventListener("change", () => { if (picker.files.length) choose(picker.files[0]); });
    const sample = button(loading === "sample" ? t("loading") :
      t("sample"), () => load("sample"));
    const github = button(loading === "releases" ? t("checking") :
      t("catalog"), () => load("releases"), "", "share");
    const submit = button(t("send"), send, "primary", "upload");
    github.disabled = sample.disabled = submit.disabled = !!loading;
    return el("div", "stack",
      title(t("sendTitle")),
      note("CarPlay " + state.version + " · ZIP " + t("limit") + size(state.limit)),
      note(t("demoOnly")),
      el("label", "button file-picker" + (file ? "" : " primary"), icon("file"),
        file ? t("chooseOther") : t("chooseFile"), picker),
      state.sample ? sample : note(t("lastBuild")),
      file ? el("div", "file-name", el("bdi", "", file.name), el("small", "", size(file.size))) : null,
      file ? submit : null,
      el("div", "stack release", el("h2", "", "GitHub Releases"), note(repo), github,
        releases ? releaseList() : null,
        catalogError ? note(t(rateLimited ? "catalogLimit" : "noGithub")) : null,
        catalogError ? link(t("allReleases"), "https://github.com/" + repo + "/releases") : null), close());
  }

  function screen() {
    switch (mode) {
      case "pair":
      case "pairing": return pairing();
      case "approve": return el("div", "stack", title(t("compare")),
        el("strong", "code", state.code),
        note(t("confirmHint")), close());
      case "ready": return state.readonly ? el("div", "stack", title(t("historyTab")),
        note("CarPlay " + state.version + t("readonly")), history(state.history), close()) : selectFile();
      case "sending": return el("div", "stack", title(t("sendingFile")),
        meter(), button(t("abort"), cancel));
      case "sent": return el("div", "stack", icon("check"), title(t("received")));
      case "cancelling": return title(t("ending"));
      case "cancelled": return title(t("ended"));
      default: return el("div", "stack",
        title(mode === "unknown" ? t("unconfirmed") :
          t("closed")),
        note(t("uncertain")));
    }
  }

  function render() {
    panel.replaceChildren(screen());
  }

  header("iPhone", render);
  render();
})();
