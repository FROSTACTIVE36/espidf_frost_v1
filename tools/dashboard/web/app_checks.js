"use strict";
/* The App simulator's requirement checks. Each one runs an app version against a fresh simulated Aura (new firmware). */

const localDate = (addDays = 0) => { const d = new Date(); d.setDate(d.getDate() + addDays); return d.toLocaleDateString("en-CA"); };

/** A small configuration in the shape the app sends. */
function sampleConfig(label = "Call home") {
  const window = { start_date: localDate(), end_date: localDate(21), days: [] };
  return {
    _meta: { schema_ver: 6, device: "FROST" },
    reminders: {
      hydration: { enabled: true, ...window, abs: { times: [10, 12, 14, 16, 18].map((h) => ({ h, m: 0 })) }, display_ms: 60000, require_ack: true },
      stretch: { enabled: true, ...window, abs: { times: [{ h: 12, m: 30 }] }, display_ms: 60000, require_ack: true },
      custom: { enabled: true, require_ack: true, display_ms: 60000, events: [{ id: "custom_001", label, enabled: true, ...window, display_ms: 60000,
        times: [{ h: 17, m: 0 }], text_x: 120, text_y: 100, text_size: 1, text_color: 65535, text_align: 1, text_width: 180 }] },
    },
  };
}

/** What the app does right after connecting. */
async function handshake(app, client) {
  await client.readMacAddress();
  await client.syncCurrentTime();
  await client.otaInfo();
  if (app.readAttention) await app.readAttention(client);
}

/** Codes such as ERROR:BUSY or JSON_BEGIN, which must never reach the user. */
const showsCode = (text) => /ERROR|OK:|JSON|BLE\b|_/.test(text);

/** Aura must end up with exactly what the app sent. `shifts` moves the name along, so that it meets the app's
    40-letter pieces at different places. Names are as long as the app allows: 20 letters, where an emoji counts as two. */
const arrives = (label, shifts = [0]) => async ({ app, client, aura }) => {
  await handshake(app, client);
  for (const shift of shifts) {
    const config = sampleConfig(label);
    config.reminders.custom.events[0].id += "x".repeat(shift);
    await client.sendJsonConfiguration(config);
    if (aura.receivedText !== JSON.stringify(config)) throw new Error("The app says it worked, but the name was damaged on the way.");
  }
  return "Aura is using exactly the JSON the app sent.";
};

/** The action must fail, with a message in plain words. */
const failsPlainly = (action) => async (context) => {
  let message;
  try { await action(context); } catch (error) { message = error.message; }
  if (message === undefined) throw new Error("The app reported success although it failed.");
  if (showsCode(message)) throw new Error(`The user would see a device code: "${message}"`);
  return `The user sees: "${message}"`;
};

const CHECKS = [
  { name: "Connect a new phone and pair", requirement: "NFR-SEC-01", run: async ({ app, client, aura }) => {
    await handshake(app, client);
    if (!aura.encrypted) throw new Error("The app went on without pairing.");
    return "Paired, and the clock is set.";
  } },
  { name: "Sync habits to a paired Aura", requirement: "FR-APP-02", paired: true, run: arrives("Call home") },
  { name: "Sync a habit name with emoji", requirement: "FR-APP-02", paired: true, run: arrives("💧".repeat(10), [0, 1, 20, 21]) },
  { name: "Sync a Telugu habit name", requirement: "FR-APP-02", paired: true, run: arrives("నీళ్ళుతాగండి".repeat(2).slice(0, 20), [0, 20]) },
  { name: "Aura is busy for a moment", requirement: "NFR-CON-01", paired: true, faults: { busy: 2 }, run: async ({ app, client }) => { await handshake(app, client); return "The app tried again and went on."; } },
  { name: "The user refuses pairing", requirement: "FR-APP-02", faults: { refusePairing: true }, run: failsPlainly(({ app, client }) => handshake(app, client)) },
  { name: "Aura rejects the JSON", requirement: "FR-APP-02", paired: true, faults: { rejectJson: true }, run: failsPlainly(({ client }) => client.sendJsonConfiguration(sampleConfig())) },
  { name: "Bluetooth drops during sync", requirement: "FR-APP-02", paired: true, faults: { dropAfterChunks: 5 }, run: failsPlainly(({ client }) => client.sendJsonConfiguration(sampleConfig())) },
];

async function runCheck(check, version, firmware = "spiritual", speed = 10) {
  const clock = makeClock(speed);
  const app = version.create(clock.setTimeout, clock.Date);
  const aura = new SimulatedAura(firmware, clock, check.faults);
  const client = new app.FrostBleClient(asBluetoothDevice(aura, () => {}));
  try {
    await client.connect();
    aura.encrypted = !!check.paired;
    return { pass: true, detail: await check.run({ app, client, aura }) };
  } catch (error) { return { pass: false, detail: error.message }; }
  finally { await client.disconnect().catch(() => {}); }
}

/** Every check on every app version: { check name: { version id: { pass, detail } } } */
async function runAllChecks() {
  return Object.fromEntries(await Promise.all(CHECKS.map(async (check) => [check.name,
    Object.fromEntries(await Promise.all(Object.entries(APP_CLIENTS).map(async ([id, version]) => [id, await runCheck(check, version)])))])));
}

/** What a new phone does first, for the Compatibility tab. These run with either firmware. */
const COMPATIBILITY = [
  { name: "Connect and set the clock", run: async ({ app, client }) => { await handshake(app, client); return "Connected."; } },
  { name: "Sync a schedule", run: arrives("Call home") },
  { name: "Set up the bottle", run: async ({ app, client, aura }) => {
    await handshake(app, client);
    if (app.runBottleSetup) { await app.runBottleSetup(client, () => {}); return "Followed to the end and saved."; }
    const reply = await client.sendAndRead("BOTTLE:LEARN_START");
    if (reply.startsWith("ERROR") || aura.bottle.startedAt === null) throw new Error(reply);
    return "Starts on Aura. This version does not follow the steps.";
  } },
  { name: "Turn Do Not Disturb on", run: async ({ app, client }) => {
    await handshake(app, client);
    const reply = await client.sendAndRead("DND:ON");
    if (reply !== "OK:DND_ON") throw new Error(reply);
    return "On.";
  } },
];

if (typeof module !== "undefined") module.exports = { CHECKS, runCheck, sampleConfig };
