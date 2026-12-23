"use strict";
/* What Aura makes of a configuration. The rules follow main/config_parser.cpp and main/reminder_types.hpp on Frost_Spiritual. */
const MAX_JSON = 8191;
const LIMITS = { times: 48, habitTimes: 24, medicines: 8, doses: 8, custom: 16, sadhana: 8 };
const PART_NAMES = { hydration: "Water", stretch: "Stretch", eye: "Eye rest", walk: "Walk", meditation: "Meditation", medication: "Medicines",
  custom: "Custom habits", sadhana: "Sadhana", bottle_clean: "Bottle cleaning" };
const DAY_NAMES = ["mon", "tue", "wed", "thu", "fri", "sat", "sun"];

const isObject = (value) => !!value && typeof value === "object" && !Array.isArray(value);
const list = (value) => (Array.isArray(value) ? value : []);
const pad2 = (n) => String(n).padStart(2, "0");
const isTime = (t) => isObject(t) && t.h >= 0 && t.h <= 23 && t.m >= 0 && t.m <= 59;
const clockText = (t) => (isTime(t) ? `${pad2(t.h)}:${pad2(t.m)}` : "wrong time");
const today = () => new Date().toLocaleDateString("en-CA");

function isDate(text) {
  if (!/^\d{4}-\d{2}-\d{2}$/.test(text ?? "")) return false;
  const date = new Date(text + "T00:00:00Z");
  return !Number.isNaN(date.getTime()) && date.toISOString().startsWith(text);
}
function daysText(days) {
  const chosen = DAY_NAMES.filter((d) => list(days).includes(d));
  return !chosen.length || chosen.length === 7 ? "every day" : chosen.map((d) => d[0].toUpperCase() + d.slice(1)).join(", ");
}

/** Every reminder in a configuration as { name, on, when, dates, off (why Aura ignores it), notes }. */
function reminderRows(config) {
  const rows = [], r = isObject(config.reminders) ? config.reminders : {};
  const add = (name, part, times, limit, from, to, on, extra = "") => {
    const row = { name, on, when: "", dates: "", off: "", notes: [] };
    row.when = [times.length ? times.join(", ") : "no times", extra, daysText(part.days)].filter(Boolean).join(" · ");
    row.dates = from || to ? `${from ?? "?"} to ${to ?? "?"}` : "no dates";
    if (!times.length || times.every((t) => t.includes("wrong time"))) row.off = "it has no usable times";
    else if (!isDate(from) || !isDate(to)) row.off = "it has no valid start and end date";
    else if (from > to) row.off = "its end date is before its start date";
    else if (to < today()) row.off = `it ended on ${to}`;
    else if (from > today()) row.notes.push(`starts on ${from}`);
    if (times.length > limit) row.notes.push(`has ${times.length} times and Aura keeps ${limit}`);
    rows.push(row);
  };
  for (const key of ["hydration", "stretch", "eye", "walk"]) {
    const part = r[key];
    if (!isObject(part)) continue;
    const times = list(part.abs?.times).map(clockText), every = part.interval;
    if (isObject(every)) {
      const good = every.every_min >= 15 && every.every_min <= 720 && isTime(every.start) && isTime(every.end) && clockText(every.start) <= clockText(every.end);
      times.push(good ? `every ${every.every_min} min from ${clockText(every.start)} to ${clockText(every.end)}` : "wrong time in the interval");
    }
    add(PART_NAMES[key], part, times, LIMITS.times, part.start_date, part.end_date, !!part.enabled);
  }
  if (isObject(r.meditation)) {
    const m = r.meditation;
    add(PART_NAMES.meditation, m, list(m.times).map((t) => `${clockText(t?.start)} to ${clockText(t?.end)}`), LIMITS.habitTimes, m.start_date, m.end_date, !!m.enabled);
  }
  for (const m of list(r.medication?.medicines)) add(`Medicine: ${m.label ?? "no name"}`, m, list(m.doses).map(clockText), LIMITS.doses, m.start, m.end, !!r.medication.enabled && m.enabled !== false);
  for (const e of list(r.custom?.events)) add(`Custom: ${e.label ?? "no name"}`, e, list(e.times).map(clockText), LIMITS.habitTimes, e.start_date, e.end_date, !!r.custom.enabled && e.enabled !== false);
  if (isObject(r.bottle_clean)) {
    const b = r.bottle_clean;
    add(PART_NAMES.bottle_clean, b, [clockText(b.time)], 1, b.start_date, b.end_date, !!b.enabled, b.interval_days > 1 ? `every ${b.interval_days} days` : "");
  }
  return rows;
}

/** { errors: Aura refuses it, warnings: Aura takes it but not all of it works, bytes } */
function checkConfig(config) {
  const errors = [], warnings = [];
  if (!isObject(config) || !isObject(config.reminders)) return { errors: ["This is not a FROST configuration: it has no reminders section."], warnings, bytes: 0 };
  if (config._meta?.schema_ver !== 6) errors.push("Aura expects _meta.schema_ver 6.");
  const bytes = new TextEncoder().encode(JSON.stringify(config)).length;
  if (bytes > MAX_JSON) errors.push(`${bytes} bytes. Aura takes at most ${MAX_JSON}.`);
  const counts = [["medicines", config.reminders.medication?.medicines, LIMITS.medicines], ["custom habits", config.reminders.custom?.events, LIMITS.custom], ["sadhanas", config.reminders.sadhana?.items, LIMITS.sadhana]];
  for (const [name, items, limit] of counts) if (list(items).length > limit) warnings.push(`It has ${items.length} ${name} and Aura keeps ${limit}.`);
  for (const row of reminderRows(config)) {
    if (row.on && row.off) warnings.push(`${row.name} will not show: ${row.off}.`);
    if (row.on) warnings.push(...row.notes.map((note) => `${row.name} ${note}.`));
  }
  return { errors, warnings, bytes };
}

/** Differences as { path, before, after }. Items of a list are matched by their id when they have one. */
function compareConfigs(a, b) {
  const flatten = (value, path, into) => {
    if (Array.isArray(value)) {
      if (value.some((v) => typeof v === "object" && v !== null)) value.forEach((v, i) => flatten(v, `${path}[${v?.id ?? i + 1}]`, into));
      else into.set(path, JSON.stringify(value));
    } else if (isObject(value)) {
      if (isTime(value) && Object.keys(value).length === 2) into.set(path, clockText(value));
      else for (const [key, v] of Object.entries(value)) flatten(v, path ? `${path}.${key}` : key, into);
    } else into.set(path, JSON.stringify(value));
    return into;
  };
  const left = flatten(a, "", new Map()), right = flatten(b, "", new Map());
  return [...new Set([...left.keys(), ...right.keys()])].filter((path) => left.get(path) !== right.get(path))
    .map((path) => ({ path, before: left.get(path) ?? "—", after: right.get(path) ?? "—" }));
}

/* Hands a configuration from the JSON files tab to the simulator tab. */
const HANDOVER = "frost.app.simulate";
function openInSimulator(config) {
  sessionStorage.setItem(HANDOVER, JSON.stringify(config));
  if (window.parent !== window && typeof window.parent.showTab === "function") window.parent.showTab("appsim");
  else location.href = "/appsim";
}
function takeHandedOver() {
  const text = sessionStorage.getItem(HANDOVER);
  sessionStorage.removeItem(HANDOVER);
  return text ? JSON.parse(text) : null;
}
