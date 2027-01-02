"use strict";

// Shared presentation only. The two origins have separate API clients and controls.
const UI = (() => {
  const languages = Object.keys(messages);
  const preference = navigator.language.toLowerCase().split("-")[0];
  let language = languages.includes(preference) ? preference : "en";
  const t = key => messages[language][key] ?? messages.en[key];
  const byId = id => document.getElementById(id);
  const panel = byId("panel");

  // Dynamic strings (including filenames and release notes) are always text.
  function el(tag, className, ...children) {
    const node = document.createElement(tag);
    node.className = className;
    node.append(...children.filter(child => child != null));
    return node;
  }

  const paths = {
    rings: "M1 9a8 8 0 1 0 16 0a8 8 0 1 0-16 0M14 9a8 8 0 1 0 16 0a8 8 0 1 0-16 0M27 9a8 8 0 1 0 16 0a8 8 0 1 0-16 0M40 9a8 8 0 1 0 16 0a8 8 0 1 0-16 0",
    phone: "M7 2h10q1 0 1 1v18q0 1-1 1H7q-1 0-1-1V3q0-1 1-1Zm3 17h4M11 5h2",
    sd: "M4 22V8l6-6h10v20ZM10 7V5m3 2V5m3 2V5M7 18h10",
    history: "M3 4v6h6M3 10a9 9 0 1 1 1 7M12 7v5l4 2",
    next: "M9 5l7 7-7 7",
    back: "M15 5l-7 7 7 7",
    share: "M13 3h8v8M21 3L10 14M9 5H3v16h16v-6",
    internal: "M2 14l3-9h14l3 9v5H2Zm0 0h20M6 17h1",
    check: "M3 12l6 6L21 6",
    upload: "M12 16V3m-6 6 6-6 6 6M3 14v7h18v-7",
    file: "M5 2h9l5 5v15H5ZM14 2v6h5M9 12h6m-6 4h6",
    wifi: "M2 9a16 16 0 0 1 20 0M5 13a11 11 0 0 1 14 0M8 16a6.5 6.5 0 0 1 8 0M11 19l1 1 1-1",
    restart: "M12 2v9M7 5a9 9 0 1 0 10 0"
  };

  function icon(name) {
    const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
    const path = document.createElementNS(svg.namespaceURI, "path");
    svg.setAttribute("viewBox", name === "rings" ? "0 0 57 18" : "0 0 24 24");
    svg.setAttribute("aria-hidden", "true");
    svg.setAttribute("class", "icon " + name);
    path.setAttribute("d", paths[name]);
    svg.append(path);
    return svg;
  }

  function button(label, action, className = "", glyph) {
    const node = el("button", className, glyph ? icon(glyph) : null, label);
    node.type = "button";
    node.addEventListener("click", action);
    return node;
  }

  function link(label, url, className = "") {
    const node = el("a", "button " + className, label, icon("share"));
    node.href = url;
    node.target = "_blank";
    node.rel = "noopener noreferrer";
    return node;
  }

  function size(bytes) {
    if (!Number.isSafeInteger(bytes) || bytes < 0) return "—";
    const i = bytes < 1024 ? 0 : Math.min(3, Math.floor(Math.log(bytes) / Math.log(1024)));
    const unit = t("units")[i];
    return (bytes / (1024 ** i)).toLocaleString(t("locale"), {maximumFractionDigits: 2}) + " " + unit;
  }

  function progress(label, value) {
    const bar = el("progress", "");
    bar.max = 100;
    bar.setAttribute("aria-label", label);
    const pct = Math.max(0, Math.min(100, Math.floor(value)));
    if (Number.isFinite(pct)) bar.value = pct;
    return el("div", "meter", el("span", "", label),
      el("output", "", Number.isFinite(pct) ? pct + "%" : ""), bar);
  }

  function history(rows) {
    return rows.length
      ? el("ol", "log", ...rows.map(row => el("li", "", row)))
      : el("p", "", t("emptyHistory"));
  }

  function header(device, render) {
    const lang = button(t("languageButton"), () => {
      language = languages[(languages.indexOf(language) + 1) % languages.length];
      header(device, render);
      render();
      byId("language").focus();
    }, "language");
    lang.id = "language";
    lang.lang = t("languageCode");
    lang.setAttribute("aria-label", t("languageLabel"));
    document.documentElement.lang = t("locale");
    let credits = byId("credits");
    if (!credits) {
      credits = el("div", "credits");
      credits.id = "credits";
      document.querySelector("main").append(credits);
    }
    const author = el("a", "", "luka-dev", icon("share"));
    author.href = "https://github.com/luka-dev";
    author.target = "_blank";
    author.rel = "noopener noreferrer";
    credits.replaceChildren(
      el("span", "", t("modAuthor"), author),
      el("small", "", t("updateAuthor")));
    byId("top").replaceChildren(el("div", "top-inner",
      icon("rings"), el("strong", "device", device), el("span", "divider", "/"), "CarPlay",
      el("small", "bench-label", t("lab")), lang));
  }

  function error(message = "") {
    byId("error").textContent = message;
  }

  return {t, byId, panel, el, icon, button, link, size, progress, history, header, error};
})();
