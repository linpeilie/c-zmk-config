// FT1 codecs are independent of USB. Only SerialLink owns a Web Serial port.
const Futaba = (() => {
  "use strict";
  const fields = [
    "lo",
    "hi",
    "knee",
    "top",
    "mix",
    "drag",
    "time",
    "release",
    "div",
    "one",
    "two",
    "hold",
    "scroll",
    "x",
    "y",
  ];
  const ranges = [
    [10, 80, 1],
    [50, 140, 1],
    [0, 3500, 100],
    [4000, 10000, 100],
    [0, 100, 1],
    [15, 110, 1],
    [80, 400, 10],
    [20, 300, 10],
    [4, 60, 1],
    [0, 3, 1],
    [0, 3, 1],
    [0, 1, 1],
    [0, 1, 1],
    [0, 1, 1],
    [0, 1, 1],
  ];
  const encoder = new TextEncoder();
  const decoder = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });
  const incompatible = "设备响应不兼容。请刷入支持 FT1 的 Futaba Dev 固件，并选择对应的 USB 串口。";

  function check(condition, message = incompatible) {
    if (!condition) throw new Error(message);
  }
  function validate(p) {
    check(
      p &&
        Object.keys(p).length === fields.length + 1 &&
        typeof p.name === "string" &&
        p.name.trim() &&
        encoder.encode(p.name).length <= 24 &&
        !/[\x00-\x1f\x7f]/.test(p.name) &&
        decoder.decode(encoder.encode(p.name)) === p.name,
      "预设名称需为 1 到 24 个 UTF-8 字节，最多 8 个汉字。",
    );
    fields.forEach((key, i) => {
      const [min, max, step] = ranges[i],
        n = p[key];
      check(
        i >= 11
          ? typeof n === "boolean"
          : Number.isInteger(n) && n >= min && n <= max && (n - min) % step === 0,
        "参数超出允许范围或格式错误 · " + key,
      );
    });
    check(p.lo <= p.hi && p.lo <= p.drag, "低速增益不能超过高速增益或拖拽上限。");
    return p;
  }
  function encode(p) {
    validate(p);
    const hex = Array.from(encoder.encode(p.name), (b) => b.toString(16).padStart(2, "0")).join("");
    return [hex, ...fields.map((k) => Number(p[k]))].join(" ");
  }
  function numbers(parts, count) {
    check(parts.length === count);
    return parts.map((str) => {
      check(
        /^-?\d+$/.test(str) && Number.isSafeInteger(+str) && +str >= -2147483648 && +str <= 4294967295,
      );
      return Number(str);
    });
  }
  function snapshot({ slot, rev, data }) {
    const [model, boot, slots, keys, n, ...rest] = data;
    check(
      model === "futabadev" &&
        /^[0-4]$/.test(boot) &&
        slots === "5" &&
        keys === "49" &&
        +n === fields.length,
    );
    for (const expected of ranges.flat()) check(rest.shift() === String(expected));
    function profile() {
      const hex = rest.shift();
      check(typeof hex === "string" && /^(?:[\da-f]{2}){1,24}$/i.test(hex));
      const name = decoder.decode(Uint8Array.from(hex.match(/../g), (x) => parseInt(x, 16)));
      const values = numbers(rest.splice(0, fields.length), fields.length);
      const p = { name };
      fields.forEach((k, i) => {
        if (i >= 11) check([0, 1].includes(values[i]));
        p[k] = i < 11 ? values[i] : !!values[i];
      });
      return validate(p);
    }
    const defaults = profile(),
      draft = [],
      keep = [];
    for (let i = 0; i < 5; i++) {
      draft.push(profile());
      keep.push(profile());
    }
    check(!rest.length);
    return { slot, rev, boot: +boot, defaults, draft, keep };
  }
  function exportJSON(profile) {
    return JSON.stringify({ device: "futabadev", version: 1, profile: validate(profile) }, null, 2);
  }
  function importJSON(text) {
    const obj = JSON.parse(text);
    check(
      obj?.device === "futabadev" && obj.version === 1 && Object.keys(obj).length === 3,
      "请选择 Futaba Dev 的版本 1 预设文件。",
    );
    return validate(obj.profile);
  }

  class SerialLink {
    constructor(onLost) {
      this.onLost = onLost;
      this.seq = crypto.getRandomValues(new Uint32Array(1))[0];
    }
    async open() {
      this.port = await navigator.serial.requestPort({
        filters: [{ usbVendorId: 0x1d50, usbProductId: 0x615e }],
      });
      await this.port.open({ baudRate: 115200, bufferSize: 4096 });
      this.reader = this.port.readable.getReader();
      this.writer = this.port.writable.getWriter();
      this.readLoop();
    }
    async readLoop() {
      let buffer = "";
      const utf8 = new TextDecoder();
      try {
        while (!this.closed) {
          const { value, done } = await this.reader.read();
          if (done) break;
          buffer += utf8.decode(value, { stream: true });
          let end;
          while ((end = buffer.indexOf("\n")) >= 0) {
            const row = buffer.slice(0, end).trim();
            buffer = buffer.slice(end + 1);
            const req = this.pending;
            if (!req || !row.startsWith("FT1 " + req.id + " ")) continue;
            const [, , status, ...parts] = row.split(" ");
            if (status === "ERR") {
              req.finish(Object.assign(new Error("设备拒绝请求"), { reason: parts[0] }));
              continue;
            }
            check(status === "OK");
            const [slot, rev] = numbers(parts.splice(0, 2), 2);
            check(slot >= 0 && slot < 5 && rev >= 0);
            req.finish(null, { slot, rev, data: parts });
          }
          check(buffer.length <= 2048);
        }
        throw new Error("USB 已断开。重新连接后将从键盘读取当前设置。");
      } catch (e) {
        if (!this.closed) {
          const error = e.message === incompatible ? e : new Error("USB 连接中断，请重新连接键盘。");
          this.pending?.finish(error);
          this.onLost(error);
        }
      }
    }
    request(cmd) {
      check(!this.closed && !this.pending, "串口不可用。");
      const id = (this.seq = (this.seq + 1) >>> 0);
      return new Promise((resolve, reject) => {
        const finish = (err, value) => {
          if (this.pending?.id !== id) return;
          this.pending = null;
          clearTimeout(timer);
          if (err) reject(err);
          else resolve(value);
        };
        const timer = setTimeout(
          () =>
            finish(
              new Error(
                cmd === "GET" ? incompatible : "设备响应超时。请重新连接，核对键盘上的实际设置。",
              ),
            ),
          cmd.startsWith("SAVE") ? 5000 : 1800,
        );
        this.pending = { id, finish };
        // A blank line clears a partial request left by a previous session.
        this.writer
          .write(encoder.encode((cmd === "GET" ? "\n" : "") + "FT1 " + id + " " + cmd + "\n"))
          .catch(finish);
      });
    }
    async close() {
      if (this.closed) return;
      this.closed = true;
      this.pending?.finish(new Error("串口已关闭"));
      await Promise.allSettled([this.reader?.cancel(), this.writer?.abort()]);
      this.reader?.releaseLock();
      this.writer?.releaseLock();
      await this.port?.close().catch(() => {});
    }
  }
  return {
    SerialLink,
    fields,
    ranges,
    encode,
    validate,
    importJSON,
    exportJSON,
    snapshot,
    numbers,
    check,
  };
})();
