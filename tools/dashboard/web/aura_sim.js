"use strict";
/* A simulated Aura for the App simulator. It behaves like main/bluetooth.cpp:
     'spiritual'  Frost_Spiritual: pairing, engine lock, and one reply slot in which a late result waits until the
                  reply before it has been read
     'current'    main branch: no pairing, and a late result overwrites the slot at once */
class SimulatedAura {
  static MAX_COMMAND = 127;   // BLE_COMMAND_MAX_LEN 128, with the terminator
  static MAX_JSON = 8191;     // JSON_CONFIG_MAX_LEN 8192, with the terminator

  /** clock: { setTimeout, now }. faults: { refusePairing, busy (answers), rejectJson, dropAfterChunks } */
  constructor(firmware, clock, faults = {}) {
    this.firmware = firmware; this.clock = clock; this.faults = { ...faults };
    this.connected = false; this.encrypted = false; this.pairing = false;
    this.slot = "FROST_BLE_READY"; this.unread = false; this.late = null;
    this.json = null; this.received = null; this.receivedText = null; this.chunks = 0;
    this.bottle = { startedAt: null, saved: false };
    this.name = "FROST Aura (simulated)";
  }

  open() { this.connected = true; }
  close() { this.connected = false; this.encrypted = false; this.json = null; }

  write(bytes) {
    if (bytes.length === 0 || bytes.length > SimulatedAura.MAX_COMMAND) { this.reply("ERROR:COMMAND_TOO_LONG"); return; }
    const text = new TextDecoder().decode(bytes);
    if (this.firmware === "spiritual" && this.json === null && !this.encrypted && !SimulatedAura.readsOnly(text)) {
      this.reply("ERROR:NOT_ENCRYPTED");
      this.askToPair();
      return;
    }
    if (this.firmware === "spiritual" && this.faults.busy > 0 && /^(SET |STATS:|BOTTLE:STATUS$)/.test(text)) {
      this.faults.busy -= 1;
      this.reply("ERROR:BUSY");
      return;
    }
    this.run(text);
  }

  read() {
    const text = this.slot;
    this.unread = false;
    if (this.late !== null) { this.slot = this.late; this.late = null; }
    return text;
  }

  // ---- inside the board
  reply(text) { this.slot = text; this.unread = true; }

  lateResult(text) {
    if (this.firmware === "spiritual" && this.unread) this.late = text;
    else { this.slot = text; this.unread = false; }
  }

  static readsOnly(text) {
    if (text.startsWith("STATS:")) return text !== "STATS:RESET" && text !== "STATS:HISTORY_CLEAR";
    return ["GET_TIME", "MAC:GET", "DEVICE:GET", "DEVICE:NAME:GET", "OTA:STATUS", "OTA:INFO", "WIFI:STATUS", "BOTTLE:STATUS", "ERRORS:GET"].includes(text);
  }

  askToPair() {
    if (this.pairing || this.faults.refusePairing) return;
    this.pairing = true;
    this.clock.setTimeout(() => {   // the user accepts the request
      this.pairing = false;
      if (!this.connected) return;
      this.encrypted = true;
      this.lateResult("OK:ENCRYPTED");
    }, 2000);
  }

  run(text) {
    if (text === "JSON_BEGIN") { this.json = []; this.chunks = 0; return this.reply("OK:JSON_BEGIN"); }
    if (text.startsWith("JSON_CHUNK:")) {
      if (this.json === null) return this.reply("ERROR:JSON_BEGIN_REQUIRED");
      this.json.push(text.slice(11));
      this.chunks += 1;
      if (this.faults.dropAfterChunks && this.chunks >= this.faults.dropAfterChunks) { this.close(); return; }
      return this.reply("OK:JSON_CHUNK");
    }
    if (text === "JSON_END") return this.finishJson();
    if (text.startsWith("SET ")) return this.reply(/^SET \d{4}-\d\d-\d\d \d\d:\d\d:\d\d$/.test(text) ? "OK:TIME_SET" : "ERROR:TIME_SET_FAILED");
    if (text === "BOTTLE:LEARN_START") { this.bottle.startedAt = this.clock.now(); return this.reply("OK:BOTTLE_LEARN_QUEUED"); }
    if (text === "BOTTLE:STATUS") return this.reply(this.bottleStatus());
    const fixed = {
      "MAC:GET": "DEVICE_MAC:AA:BB:CC:DD:EE:FF", "OTA:INFO": "OTA_INFO:version=1.2.0,busy=no", "BIND:OK": "OK:BIND",
      "DND:ON": "OK:DND_ON", "DND:OFF": "OK:DND_OFF",
      "ERRORS:GET": this.firmware === "spiritual" ? "OK:ERRORS:active=;log=" : "ERROR:UNKNOWN_COMMAND",
    };
    this.reply(fixed[text] || "ERROR:UNKNOWN_COMMAND");
  }

  finishJson() {
    if (this.json === null) return this.reply("ERROR:JSON_BEGIN_REQUIRED");
    const text = this.json.join("");
    this.json = null;
    if (!text) return this.reply("ERROR:EMPTY_JSON");
    this.reply("OK:JSON_QUEUED");
    this.clock.setTimeout(() => {
      this.receivedText = text;
      try {
        if (this.faults.rejectJson || new TextEncoder().encode(text).length > SimulatedAura.MAX_JSON) throw new Error("rejected");
        this.received = JSON.parse(text);
        this.lateResult("OK:JSON_APPLIED");
      } catch { this.received = null; this.lateResult("ERROR:JSON_PARSE_FAILED"); }
    }, 100);
  }

  /** Two seconds for each of the seven steps, then saved. */
  bottleStatus() {
    let state = 0;
    if (this.bottle.startedAt !== null) {
      state = Math.min(Math.floor((this.clock.now() - this.bottle.startedAt) / 2000) + 1, 8);
      if (state === 8) this.bottle.saved = true;
    }
    const saved = this.bottle.saved;
    return `BOTTLE:state=${state},valid=${saved ? 1 : 0},empty=210.0,full=710.0,capacity=${saved ? 500 : 0}`;
  }
}

/** Dresses a link { name, open(), close(), write(bytes), read() } as the Web Bluetooth device the app's code expects. */
function asBluetoothDevice(link, log) {
  const server = {
    connected: false,
    async getPrimaryServices() {
      return [{ uuid: "debc9a78-5634-12ef-cdab-89674523f14a", async getCharacteristics() { return [characteristic]; } }];
    },
    disconnect() { server.connected = false; link.close(); },
  };
  const usable = () => { if (link.connected === false) server.connected = false; if (!server.connected) throw new Error("GATT Server is disconnected."); };
  const characteristic = {
    uuid: "4af12345-6789-abcd-ef12-3456789abcde",
    async writeValueWithoutResponse(value) {
      usable();
      const bytes = new Uint8Array(value.buffer || value);
      log("app", new TextDecoder().decode(bytes));
      await link.write(bytes);
      if (link.connected === false) server.connected = false;
    },
    async readValue() {
      usable();
      const text = await link.read();
      log("aura", text);
      return new DataView(new TextEncoder().encode(text).buffer);
    },
  };
  return { id: "console", get name() { return link.name; }, addEventListener() {}, gatt: { get connected() { return server.connected; }, async connect() { await link.open(); server.connected = true; return server; } } };
}

/** A clock that runs `speed` times faster than real time, for the app's code and the simulated Aura alike. */
function makeClock(speed) {
  const start = Date.now(), now = () => start + (Date.now() - start) * speed;
  return { now, setTimeout: (run, ms = 0) => setTimeout(run, ms / speed), Date: class extends Date { constructor(...a) { a.length ? super(...a) : super(now()); } static now() { return now(); } } };
}

if (typeof module !== "undefined") module.exports = { SimulatedAura, asBluetoothDevice, makeClock };
