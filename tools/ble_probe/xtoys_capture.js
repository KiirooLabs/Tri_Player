// xtoys_capture.js - logs every Bluetooth write/read/notification a web page makes (Web Bluetooth).
//
// How to use (Chrome or Edge, desktop):
//   1. Open the XToys page, press F12, go to the Console tab.
//   2. Paste this whole file into the console and press Enter. It must happen BEFORE you connect
//      the device (reloading the page removes the hooks - paste again after any reload).
//   3. Connect the device in XToys and use it normally (slow, deliberate steps: e.g. set
//      0 %, 25 %, 50 %, 75 %, 100 %, then 0 %, holding each ~3 s, and note the order).
//   4. Save the capture:   copy(JSON.stringify(__bleLog, null, 1))   then paste into a text file.
//
// If nothing is logged, the page may be talking from an iframe: use the console's context dropdown
// ("top") to select the frame that belongs to the app and paste again there.
(() => {
  if (window.__bleHooked) { console.log('BLE hooks already installed'); return; }
  window.__bleHooked = true;
  const t0 = performance.now();
  const rows = [];
  window.__bleLog = rows;

  const hex = v => {
    const u = v instanceof ArrayBuffer ? new Uint8Array(v)
            : ArrayBuffer.isView(v) ? new Uint8Array(v.buffer, v.byteOffset, v.byteLength)
            : new Uint8Array(0);
    return Array.from(u, x => x.toString(16).padStart(2, '0')).join(' ');
  };
  const log = (kind, uuid, data) => {
    const row = { t: Math.round(performance.now() - t0), kind, uuid, hex: data };
    rows.push(row);
    console.log(`[${row.t} ms] ${kind} ${uuid || ''} ${data || ''}`);
  };

  const C = BluetoothRemoteGATTCharacteristic.prototype;
  for (const m of ['writeValue', 'writeValueWithResponse', 'writeValueWithoutResponse']) {
    const orig = C[m];
    if (!orig) continue;
    C[m] = function (v) {
      log(m, this.uuid + ' (service ' + this.service.uuid + ')', hex(v));
      return orig.apply(this, arguments);
    };
  }
  const origRead = C.readValue;
  C.readValue = async function () {
    const r = await origRead.apply(this, arguments);
    log('read', this.uuid, hex(r));
    return r;
  };
  const origStart = C.startNotifications;
  C.startNotifications = async function () {
    log('startNotifications', this.uuid, '');
    this.addEventListener('characteristicvaluechanged', e => log('notify', this.uuid, hex(e.target.value)));
    return origStart.apply(this, arguments);
  };
  const B = navigator.bluetooth;
  const origReq = B.requestDevice.bind(B);
  B.requestDevice = function (o) { log('requestDevice', '', JSON.stringify(o)); return origReq(o); };

  console.log('BLE hooks installed. When done:  copy(JSON.stringify(__bleLog, null, 1))');
})();
