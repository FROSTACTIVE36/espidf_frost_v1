"use strict";
/* Shared by the pages in the App section. The page declares TOKEN. */
const $ = (id) => document.getElementById(id);

function el(tag, text, className) {
  const node = document.createElement(tag);
  if (text != null) node.textContent = text;
  if (className) node.className = className;
  return node;
}

function option(value, text) { const node = el("option", text); node.value = value; return node; }

async function post(name, body) {
  const r = await fetch("/api/act/" + name, { method: "POST", headers: { "Content-Type": "application/json", "X-Frost-Token": TOKEN }, body: JSON.stringify(body || {}) });
  const j = await r.json().catch(() => ({}));
  if (!r.ok || j.ok === false) throw new Error(j.output || j.error || "The console did not answer");
  return j;
}

async function getJson(url) {
  const r = await fetch(url, { cache: "no-store" });
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(j.error || "The console did not answer");
  return j;
}

/** Shows a result or an error in the page's #message line. */
function message(text, bad) { $("message").hidden = !text; $("message").textContent = text; $("message").className = bad ? "bad" : "good"; }

function outsideLink(text, url) { const a = el("a", text); a.href = url; a.target = "_blank"; a.rel = "noopener"; return a; }

/** A link to another tab of the console. */
function tabLink(text, tab) {
  const a = el("a", text);
  a.href = "/" + tab;
  a.onclick = (event) => { if (window.parent !== window && typeof window.parent.showTab === "function") { event.preventDefault(); window.parent.showTab(tab); } };
  return a;
}

/** A table row from texts, nodes or ready cells. */
function tableRow(...cells) {
  const row = el("tr");
  row.append(...cells.map((c) => { if (c instanceof Node && /^T[DH]$/.test(c.tagName)) return c; const td = el("td"); td.append(c); return td; }));
  return row;
}

const dayText = (iso) => new Date(iso).toLocaleDateString([], { day: "numeric", month: "short", year: "numeric" });

// ---- requirements
const PLATFORMS = { web: "Web", android: "Android", ios: "iPhone" };
const STATUSES = { none: "Not started", partial: "Partly", pr: "In a pull request", main: "On main", checked: "Checked on a phone" };
const PLATFORMS_OF = { Web: ["web"], Android: ["android"], iPhone: ["ios"], "Web and Android": ["web", "android"], All: ["web", "android", "ios"] };
const isDone = (status) => status === "main" || status === "checked";

/** A bar with one part for each status, and its key. counts: { status: number } */
function statusBar(counts) {
  const bar = el("div", null, "bar"), key = el("div", null, "key"), total = Object.values(counts).reduce((a, b) => a + b, 0);
  for (const status of Object.keys(STATUSES).reverse()) {
    if (!counts[status]) continue;
    const part = el("i", null, "s-" + status);
    part.style.width = (100 * counts[status]) / total + "%";
    bar.append(part);
    key.append(el("span", `${STATUSES[status]}: ${counts[status]}`, "s-" + status));
  }
  return [bar, key];
}
function countStatuses(requirements, platforms) {
  const counts = {};
  for (const r of requirements) for (const p of platforms) counts[r[p]] = (counts[r[p]] || 0) + 1;
  return counts;
}
