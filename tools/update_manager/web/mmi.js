"use strict";

(() => {
  const {t, byId, panel, el, icon, button, link, size, progress, history, header, error} = UI;
  let state, poll, pending = false, generation = 0;
  let source = "phone", storage = "internal", confirmation = null;

  // A command belongs to the screen that created its button. Never replay a
  // command or replace its nonce when a newer screen arrives from the server.
  async function request(command, nonce) {
    if (pending || (command && nonce !== state?.nonce)) return;
    clearTimeout(poll);
    const current = ++generation;
    if (command) {
      pending = true;
      confirmation = null;
      error();
      panel.setAttribute("aria-busy", "true");
    }
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 20000);
    try {
      const options = {cache: "no-store", mode: "same-origin", redirect: "error", signal: controller.signal};
      if (command) {
        options.method = "POST";
        options.headers = {"Content-Type": "application/json"};
        options.body = JSON.stringify({command, nonce, async: "1"});
      }
      const response = await fetch(command ? "/api/command" : "/api/state", options);
      const next = await response.json();
      if (current !== generation) return;
      if (!response.ok) {
        error(next.error || t("unavailable"));
        if (command) poll = setTimeout(() => request(), 0);
        return;
      }
      const changed = !state || state.nonce !== next.nonce || state.phase !== next.phase ||
        (next.phase === "installing" && (next.progress !== state.progress || next.abortable !== state.abortable));
      if (changed) confirmation = null;
      if (next.phase === "browse") source = "sd";
      state = next;
      if (changed || command) {
        render();
        if (command || document.activeElement === document.body) panel.focus({preventScroll: true});
      } else if (state.phase === "receiving") {
        panel.querySelector(".meter").replaceWith(transferProgress());
      }
      if (["pairing", "approve", "ready", "receiving", "installing", "browse", "selected", "verified"].includes(state.phase)) {
        poll = setTimeout(() => request(), state.phase === "installing" ? 150 : state.phase === "receiving" ? 350 : 1200);
      }
    } catch {
      if (current !== generation) return;
      state = null;
      error(t("noResponse"));
      panel.replaceChildren(button(t("refreshStatus"), () => {
        error();
        request();
      }));
      byId("bench").replaceChildren();
    } finally {
      clearTimeout(timeout);
      if (current === generation) {
        pending = false;
        panel.removeAttribute("aria-busy");
      }
    }
  }

  function action(label, command, style = "", glyph) {
    const nonce = state.nonce;
    return button(label, () => request(command, nonce), style, glyph);
  }

  const cancel = () => action(t("cancel"), "CANCEL", "subtle");
  const heading = label => el("h2", "", label);
  const note = text => el("p", "", text);
  const actions = (...nodes) => el("div", "actions", ...nodes);
  const info = (...nodes) => el("div", "info", ...nodes);
  const row = (key, value) => el("div", "row", el("span", "", key), el("strong", "", value));
  const volume = key => key === "internal" ? t("internal") : key.toUpperCase();
  const transferProgress = () => progress(t("receiving"), state.progress);

  function chooseSource(next) {
    if (pending) return;
    error();
    if (next === "history") return request("HISTORY", state.nonce);
    source = next;
    if (state.phase !== "idle") request("CANCEL", state.nonce);
    else render();
  }

  function navigation() {
    const options = [["phone", t("phoneTab")], ["sd", t("sdTab")],
      ["history", t("historyTab")]];
    const selected = state.phase === "history" ? "history" : source;
    return el("nav", "tabs", ...options.map(([id, label]) => {
      const tab = button(label, () => chooseSource(id), "", id);
      if (selected === id) tab.setAttribute("aria-current", "page");
      tab.disabled = state.recovery && id !== "history";
      return tab;
    }));
  }

  function phoneSource() {
    const nonce = state.nonce;
    const choices = el("fieldset", "choices", el("legend", "", t("storageTitle")));
    for (const id of ["internal", "sd1", "sd2"]) {
      const input = el("input", "");
      input.type = "radio";
      input.name = "storage";
      input.value = id;
      input.checked = storage === id;
      input.addEventListener("change", () => { storage = id; });
      choices.append(el("label", "option", input, icon(id === "internal" ? id : "sd"),
        el("span", "", volume(id)), el("small", "", size(state.space[id]) + t("free"))));
    }
    return el("div", "split", info(heading(t("transferTitle")),
      note(t("transferHint")),
      button(t("openTransfer"), () => request("OPEN " + storage, nonce), "primary", "wifi")), choices);
  }

  function cardSource() {
    return el("div", "split", info(heading(t("cardTitle")),
      note(t("cardHint"))),
      el("div", "list", ...[1, 2].map(n => action("SD" + n, "SD " + n, "item", "sd"))));
  }

  function browse() {
    const files = state.items.map(item => action(item.label, "SELECT " + item.id, "item", "file"));
    return el("div", "split", info(heading(volume(state.storage)),
      note(t("choosePackage")),
      actions(action(t("rescan"), "SD " + state.storage.slice(-1)), cancel())),
      el("div", "list", ...files, files.length ? null : note(t("noMatches"))));
  }

  function pairing() {
    const url = new URL(state.url);
    const local = ["127.0.0.1", "localhost", "[::1]"].includes(url.hostname);
    const image = el("img", "qr");
    image.alt = t("qrAlt");
    image.addEventListener("error", () => image.replaceWith(note(t("noQr"))));
    image.src = "/qr.svg?" + encodeURIComponent(state.nonce);
    return el("div", "split pairing", info(
      heading(state.readonly ? t("viewHistory") : t("connectPhone")),
      note(local ? t("loopbackHint") :
        t("scanHint")),
      el("div", "address", url.origin + "/", el("strong", "code", state.code)),
      actions(local && url.protocol === "http:" ? link(t("phoneWindow"), url.href, "primary") : null, cancel())),
      image);
  }

  function connection() {
    const approve = state.phase === "approve";
    return info(
      heading(approve ? t("compareQuestion") :
        state.readonly ? t("historyShared") : t("connected")),
      approve ? el("strong", "code", state.code) : null,
      note(approve ? t("compareHint") :
        state.readonly ? t("readonlyHint") :
          t("chooseHint")),
      state.phase === "receiving" ? transferProgress() : null,
      actions(approve ? action(t("match"), "PAIR", "primary", "check") : null, cancel()));
  }

  function review() {
    const verified = state.phase === "verified";
    const details = el("div", "summary",
      row(t("source"), state.source),
      row(t("size"), size(state.filesize)),
      row(t("storage"), volume(state.storage)));
    if (verified) details.prepend(row(t("modVersion"), state.version + " → " + state.target));
    return el("div", "split", info(
      heading(verified ? t("verified") : t("selected")),
      note(verified ? t("changes") :
        t("checkHint")),
      actions(verified ? confirmButton("INSTALL", t("review")) :
        action(t("checkPackage"), "CHECK", "primary", "check"), cancel())), details);
  }

  function confirmButton(command, label) {
    const node = button(label, () => {
      confirmation = command;
      render();
      panel.focus();
    }, "primary");
    node.disabled = !state.safe;
    return node;
  }

  function confirmScreen() {
    const install = confirmation === "INSTALL";
    const title = install ? state.version + " → " + state.target :
      t("rollbackQuestion");
    const label = install ? t("restartInstall") :
      t("restartRollback");
    return info(heading(title),
      note(t("simulateRestart")),
      state.carplay ? el("p", "warning", t("disconnect")) : null,
      actions(action(label, confirmation, "primary", "restart"), button(t("back"), () => {
        confirmation = null;
        render();
      }, "subtle", "back")));
  }

  function result() {
    const completed = state.phase === "complete";
    const recovery = state.phase === "recovery";
    return info(heading(completed ? t("complete") :
      recovery ? t("recovery") : t("stopped")),
      completed ? note(t("running") + state.version + " · " +
        (state.carplay ? t("carplayOnline") : t("carplayWaiting"))) :
        note(state.message || t("seeHistory")),
      completed && state.cleanup ? note(t("cleanupOk")) : null,
      history(state.history),
      actions(action(t("historyTab"), "HISTORY", "primary", "history"),
        recovery ? null : action(t("chooseSource"), "CANCEL")));
  }

  function content() {
    if (confirmation) return confirmScreen();
    switch (state.phase) {
      case "idle": return source === "sd" ? cardSource() : phoneSource();
      case "history": return info(heading(t("recent")), history(state.history),
        actions(action(t("shareHistory"), "RESULT", "", "phone"),
          state.rollback ? confirmButton("ROLLBACK", t("rollback")) : null));
      case "browse": return browse();
      case "pairing": return pairing();
      case "approve":
      case "ready":
      case "receiving": return connection();
      case "selected":
      case "verified": return review();
      case "installing": return info(progress(t("installing"), state.progress),
        state.abortable ? actions(cancel()) : null);
      case "reboot": return info(heading(t("pending")),
        note(t("startupHint")),
        action(t("startup"), "BOOT", "primary", "restart"));
      default: return result();
    }
  }

  function toggle(label, key, value) {
    const node = action(label, key + (value ? " 0" : " 1"), "switch");
    node.setAttribute("role", "switch");
    node.setAttribute("aria-checked", String(value));
    node.disabled = state.phase === "reboot" || (state.recovery && key === "CARPLAY") ||
      (state.phase === "installing" && (!state.abortable || key !== "SAFE" || !value));
    return node;
  }

  function render() {
    document.title = byId("title").textContent = t("title");
    if (!state) return;
    byId("version").replaceChildren(el("span", "", "CarPlay ", el("strong", "", state.version)),
      el("span", "", "MMI ", el("strong", "", state.mmi)));
    const home = !confirmation && ["idle", "history"].includes(state.phase);
    panel.replaceChildren(...(home ? [navigation()] : []), el("div", "content", content()));
    byId("bench").replaceChildren(el("span", "", t("conditions")),
      toggle(t("parked"), "SAFE", state.safe),
      toggle("CarPlay", "CARPLAY", state.carplay));
    if (!state.safe) panel.append(el("p", "warning", t("powerWarning")));
    if (state.cleanup === false) panel.append(el("p", "warning", t("cleanupWarning")));
  }

  header("MMI", render);
  render();
  request();
})();
