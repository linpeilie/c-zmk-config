// Run after node web/build.mjs with Playwright installed. No hardware access.
const { chromium } = require("playwright");
const { readFileSync } = require("node:fs");
const { pathToFileURL } = require("node:url");
const { resolve } = require("node:path");
const { createServer } = require("node:http");
const assert = require("node:assert/strict");

function installSerialFixture() {
  const ranges =
    "10 80 1 50 140 1 0 3500 100 4000 10000 100 0 100 1 15 110 1 80 400 10 20 300 10 4 60 1 0 3 1 0 3 1 0 1 1 0 1 1 0 1 1 0 1 1";
  const initial = "467574616261 40 90 500 8000 50 55 200 100 24 1 2 1 1 1 1";
  const keyboard = (window.device = {
    draft: Array(5).fill(initial),
    saved: Array(5).fill(initial),
    slot: 0,
    boot: 0,
    rev: 1,
    log: [],
    ms: 100,
  });
  function dispatch(line) {
    keyboard.log.push(line);
    const [prefix, id, op, ...args] = line.split(" ");
    if (prefix !== "FT1" || line.length >= 160) throw Error(line);
    let payload = "",
      err;
    const d = keyboard;
    switch (op) {
      case "GET":
        payload =
          (d.wrong ? "other" : "futabadev") +
          " " +
          d.boot +
          " 5 49 15 " +
          ranges +
          " " +
          initial +
          d.draft.map((p, i) => " " + p + " " + d.saved[i]).join("");
        break;
      case "INFO":
        payload = "238100 55 876 82 1 2 0 1 2 0 1";
        break;
      case "HEAT":
        payload = Array.from({ length: 49 }, (_, i) => (i === 39 ? 145 : i)).join(" ");
        break;
      case "TRACE": {
        d.trace = +args[0];
        payload = "0 2000 1200";
        if (d.trace) {
          d.ms += 16;
          payload +=
            " " +
            d.ms +
            " 20 12 13 7 1320 16 13 " +
            (d.trace === 2 ? "2 6 900 450 1300 620" : "1 0 0 0 0 0");
        }
        break;
      }
      case "SET":
      case "USE":
      case "SAVE":
        if (d.race) {
          d.slot = 2;
          d.rev++;
          d.race = false;
        }
        if (+args[0] !== d.slot || +args[1] !== d.rev) {
          err = "STALE";
          break;
        }
        if (op === "SAVE" && d.reject) {
          err = "FLASH";
          d.reject = false;
          break;
        }
        if (op === "SET") {
          if (args.length !== 18 || +args[4] > 140) throw Error(line);
          d.draft[d.slot] = args.slice(2).join(" ");
        } else if (op === "SAVE") {
          d.saved[d.slot] = d.draft[d.slot];
          d.boot = d.slot;
        } else d.slot = +args[2];
        d.rev++;
        break;
      default:
        throw Error("Unexpected command " + op);
    }
    return "FT1 " + id + (err ? " ERR " + err : " OK " + d.slot + " " + d.rev + " " + payload) + "\n";
  }
  Object.defineProperty(navigator, "serial", {
    value: {
      async requestPort() {
        let rx;
        return {
          open: async () => {},
          close: async () => {},
          readable: new ReadableStream({
            start(c) {
              rx = c;
              keyboard.interrupt = () => rx.close();
            },
          }),
          writable: new WritableStream({
            async write(buf) {
              const line = new TextDecoder().decode(buf).trim();
              const response = dispatch(line);
              const bytes = new TextEncoder().encode("FT1 0 ERR STALE\n" + response);
              await new Promise((ok) => setTimeout(ok, 9));
              for (let i = 0; i < bytes.length; i += 43) rx.enqueue(bytes.slice(i, i + 43));
            },
          }),
        };
      },
    },
  });
}

async function run(browser, url, full) {
  const page = await browser.newPage({ viewport: { width: 1160, height: 830 }, colorScheme: "light" });
  const errors = [];
  page.on("pageerror", (e) => {
    errors.push(e);
    console.error(e);
  });
  page.setDefaultTimeout(4500);
  await page.addInitScript(installSerialFixture);
  await page.goto(url);
  const click = (selector) => page.locator(selector).click();
  const action = (op) => click("[data-do=" + op + "]");
  const nav = (i) => click("nav [data-n='" + i + "']");
  const wait = (condition) => page.waitForFunction(condition);
  const go = async () => {
    await click(".fu-error button");
    await wait(() => document.querySelector("[data-field=hi]")?.value === "90");
  };
  async function picture(name) {
    if (full && process.env.FUTABA_SHOTS)
      await page.screenshot({ path: resolve(process.env.FUTABA_SHOTS, name + ".png"), fullPage: true });
  }
  try {
    await picture("welcome");
    await go();
    await wait(() => document.getElementById("fu-percent").textContent === "82%");
    await picture("curve");
    const set = async (k, n) =>
      page.locator("[data-field=" + k + "]").evaluate((e, n) => {
        e.value = n;
        e.dispatchEvent(new Event("input", { bubbles: true }));
      }, n);
    const changed = () => wait(() => document.getElementById("fu-state").textContent.includes("未保存"));
    await set("hi", 75);
    await changed();
    assert.equal(await page.evaluate(() => device.draft[0].split(" ")[2]), "75");
    assert.equal(await page.evaluate(() => device.saved[0].split(" ")[2]), "90");
    await click("#fu-connect");
    await click(".fu-error button");
    await wait(() => document.querySelector("[data-field=hi]")?.value === "75");
    await page.evaluate(() => {
      device.reject = true;
    });
    await action("save");
    await wait(() => document.getElementById("fu-alert").textContent.includes("写入失败"));
    await action("save");
    await wait(
      () => device.saved[0].split(" ")[2] === "75" && !document.getElementById("fu-actions").inert,
    );
    await action("default");
    await changed();
    await action("undo");
    await wait(() => document.getElementById("fu-state").textContent.includes("已保存"));
    assert.equal(await page.inputValue("[data-field=hi]"), "75");
    if (!full) return;

    const handle = await page.locator('[data-dot="1"]').first().boundingBox();
    await page.mouse.move(handle.x + handle.width / 2, handle.y + handle.height / 2);
    await page.mouse.down();
    await page.mouse.move(handle.x - 60, handle.y - 15, { steps: 12 });
    await page.mouse.up();
    await changed();
    await click("summary");
    await set("knee", 800);
    await wait(() => device.draft[0].split(" ")[3] === "800");
    await click('[data-do=mode][data-n="1"]');
    await set("drag", 70);
    await wait(() => device.draft[0].split(" ")[6] === "70");
    await nav(2);
    await page.selectOption("[data-field=one]", "3");
    await click("[data-field=x]");
    await wait(() => device.draft[0].endsWith("3 2 1 1 0 1"));
    await nav(5);
    await page.fill("#fu-name", "测试<1>");
    await action("rename");
    await changed();
    await wait(() => device.draft[0].startsWith("e6b58b"));
    const download = page.waitForEvent("download");
    await action("export");
    const path = await (await download).path();
    const preset = JSON.parse(readFileSync(path, "utf8"));
    assert.equal(preset.profile.name, "测试<1>");
    await page.selectOption("#fu-slot", "1");
    await wait(() => device.slot === 1 && !document.getElementById("fu-screen").inert);

    const upload = async (file) => {
      const choose = page.waitForEvent("filechooser");
      await action("import");
      await (await choose).setFiles(file);
    };
    await upload(path);
    await wait(() => device.draft[1] === device.draft[0]);
    preset.profile.hi = 145;
    await upload({
      name: "bad.json",
      mimeType: "application/json",
      buffer: Buffer.from(JSON.stringify(preset)),
    });
    await wait(() => document.getElementById("fu-alert").textContent.includes("范围"));
    assert(await page.evaluate(() => device.draft[1] === device.draft[0]));
    await action("save");
    await wait(() => device.boot === 1 && !document.getElementById("fu-screen").inert);
    assert.equal(await page.evaluate(() => device.saved[0].split(" ")[2]), "75");
    await nav(1);
    await click('[data-do=mode][data-n="0"]');
    await page.evaluate(() => {
      device.race = true;
    });
    await set("hi", 100);
    await wait(() => document.getElementById("fu-slot").value === "2");
    assert.equal(await page.inputValue("[data-field=hi]"), "90");
    await page.evaluate(() => {
      device.slot = 4;
      device.rev++;
    });
    await wait(() => document.getElementById("fu-slot").value === "4");
    await nav(3);
    await wait(() => document.querySelectorAll("#fu-trace polyline").length === 2);
    await click('[data-do=pad][data-n="1"]');
    await wait(() => document.querySelectorAll("#fu-trace circle[r='8']").length === 2);
    await nav(4);
    await wait(
      () => device.trace === 0 && document.querySelectorAll("#fu-heat [data-key]").length === 49,
    );
    await page.locator('#fu-heat [data-key="39"]').hover();
    assert.match(await page.textContent("#fu-keyinfo"), /145 次/);
    await page.emulateMedia({ colorScheme: "dark" });
    await page.setViewportSize({ width: 360, height: 820 });
    for (const i of [0, 1, 2, 3, 4, 5]) {
      await nav(i);
      await page.waitForTimeout(140);
      assert(
        await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth),
        "overflow on page " + i,
      );
      await picture("mobile" + i);
    }
    await page.evaluate(() => device.interrupt());
    await wait(() => document.querySelector(".fu-error button:enabled"));
    await page.evaluate(() => {
      device.wrong = true;
      device.log = [];
    });
    await click(".fu-error button");
    await wait(() => document.getElementById("fu-alert").textContent.includes("不兼容"));
    assert.equal(await page.evaluate(() => device.log.length), 1);
  } catch (e) {
    console.error((await page.locator("body").innerText()).slice(0, 700));
    console.error(await page.evaluate(() => device.log.slice(-5)));
    throw e;
  } finally {
    await page.close();
    assert.deepEqual(errors, []);
  }
}

(async () => {
  const path = resolve("dist/index.html");
  const server = createServer((req, res) => {
    res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
    res.end(readFileSync(path));
  });
  await new Promise((ok) => server.listen(0, "127.0.0.1", ok));
  try {
    const browser = await chromium.launch({
      executablePath: process.env.FUTABA_BROWSER,
      headless: true,
    });
    try {
      await run(browser, pathToFileURL(path).href, true);
      await run(browser, "http://127.0.0.1:" + server.address().port, false);
      console.log(await browser.version(), "offline and localhost passed");
    } finally {
      await browser.close();
    }
  } finally {
    server.close();
  }
})().catch((err) => {
  console.error(err);
  process.exitCode = 1;
});
