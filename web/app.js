(() => {
  "use strict";
  const el = document.getElementById("futaba"),
    q = (s) => el.querySelector(s),
    all = (s) => [...el.querySelectorAll(s)];
  const $ = (id) => q("#fu-" + id),
    screen = $("screen"),
    titles = ["仪表盘", "指针调节", "手势设置", "实时监控", "按键热力图", "配置管理"];
  const icons = {
    home: "M3 3h7v7H3zM14 3h7v7h-7zM3 14h7v7H3zM14 14h7v7h-7z",
    arrow: "M4 3l16 8-7 2-2 7zM14 14l6 6",
    hand: "M7 12V5a1.5 1.5 0 113 0v6-8a1.5 1.5 0 113 0v8-6a1.5 1.5 0 113 0v7-4a1.5 1.5 0 113 0v7a7 7 0 01-13 4L2 12a1.7 1.7 0 013-1l2 3z",
    pulse: "M2 12h5l3-9 4 18 3-9h5",
    keys: "M2 5h20v14H2zM6 9h.1M10 9h.1M14 9h.1M18 9h.1M6 12h.1M10 12h.1M14 12h.1M18 12h.1M8 15h8",
    stack: "M2 7l10-5 10 5-10 5zM2 12l10 5 10-5M2 17l10 5 10-5",
    bat: "M2 6h17v12H2zM22 10v4M5 9v6M8 9v6M11 9v6M14 9v6",
    down: "M6 9l6 6 6-6",
    undo: "M3 11a9 9 0 119 10 9 9 0 01-8-5M3 5v6h6",
    save: "M4 3h13l4 4v14H3V3zM8 3v6h8V3M7 21v-8h10v8",
    good: "M5 12l4 4L19 6",
    usb: "M12 3v16m-3-14 3-3 3 3M5 9v4l7 4m7-10v4l-7 4M10 21h4",
  };
  const ico = (n) =>
    '<span class="fu-ico" aria-hidden="true"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.75" stroke-linecap="round" stroke-linejoin="round"><path d="' +
    icons[n] +
    '"/></svg></span>';
  const menu = ["home", "arrow", "hand", "pulse", "keys", "stack"];
  q("nav").innerHTML = titles
    .map((t, i) => '<button data-do="page" data-n="' + i + '">' + ico(menu[i]) + t + "</button>")
    .join("");

  const letters = "YUIOP";
  const s = { page: 1, mode: 0, pad: 0, choose: 39, on: false };
  let link = null,
    connecting = false,
    busy = false,
    job = null,
    pending = false,
    sending = false;
  let info = null,
    counts = null,
    nextInfo = 0,
    nextHeat = 0,
    nextTrace = 0,
    tracing = 0;
  let speed = 4600,
    grab = null;
  const v = () => s.draft[s.slot],
    saved = () => s.keep[s.slot];
  const dirty = (i) => Futaba.encode(s.draft[i]) !== Futaba.encode(s.keep[i]);
  function alertUser(msg = "") {
    $("alert").hidden = !msg;
    $("alert").textContent = msg;
  }
  function escaped(t) {
    const span = document.createElement("span");
    span.textContent = t;
    return span.innerHTML;
  }
  const panel = (t, css = "") => '<section class="fu-panel ' + css + '">' + t + "</section>",
    line = (a, b) => '<div class="fu-between">' + a + b + "</div>",
    h = (t) => "<h2>" + t + "</h2>";
  const item = (t, z) => '<div class="fu-item"><span>' + t + "</span>" + z + "</div>";
  const button = (doit, t, more = "") =>
    '<button data-do="' + doit + '" ' + more + ">" + t + "</button>";
  const sw = (prop, opts) =>
    '<div class="fu-switch">' +
    opts
      .map((n, i) => button(prop, n, 'data-n="' + i + '" aria-pressed="' + (s[prop] === i) + '"'))
      .join("") +
    "</div>";
  const stats = (rows) =>
    '<div class="fu-data">' +
    rows
      .map(([k, z, u]) =>
        panel("<small>" + k + "</small><strong>" + z + "</strong><small>" + u + "</small>"),
      )
      .join("") +
    "</div>";
  const opts = {};
  for (const [key, label, unit] of [
    ["lo", "低速增益", "%"],
    ["hi", "高速增益", "%"],
    ["mix", "曲线强度", "%"],
    ["knee", "起始速度", ""],
    ["top", "满速阈值", ""],
    ["drag", "拖拽上限", "%"],
    ["time", "拖拽等待", " ms"],
    ["release", "释放延时", " ms"],
    ["div", "滚动除数", ""],
  ])
    opts[key] = [label, ...Futaba.ranges[Futaba.fields.indexOf(key)], unit];
  function slider(k) {
    const [t, min, max, step] = opts[k];
    return (
      '<label class="fu-knob"><span>' +
      t +
      '<output data-out="' +
      k +
      '"></output></span><input aria-label="' +
      t +
      '" type="range" data-field="' +
      k +
      '" min="' +
      min +
      '" max="' +
      max +
      '" step="' +
      step +
      '"></label>'
    );
  }
  function scrub() {
    all("input[type=range]").forEach((x) => {
      const k = x.dataset.field;
      x.value = v()[k];
      x.style.setProperty("--pct", (100 * (x.value - x.min)) / (x.max - x.min) + "%");
      q("[data-out=" + k + "]").textContent = v()[k] + opts[k][4];
    });
  }

  function mark(message) {
    if (!s.on) return;
    const changed = dirty(s.slot);
    $("state").dataset.dirty = changed && !pending && !sending;
    $("state").textContent =
      message ||
      (job?.op === "SAVE"
        ? "正在保存…"
        : pending || sending
          ? "正在应用…"
          : changed
            ? "试调中 · 未保存"
            : s.boot !== s.slot
              ? "已切换 · 保存后开机使用"
              : "已保存到键盘");
    q("[data-do=undo]").disabled = !changed;
    q("[data-do=save]").disabled = !changed && s.slot === s.boot;
    $("slot").replaceChildren(
      ...s.draft.map(
        (p, i) =>
          new Option(
            "0" + (i + 1) + "　" + p.name + (dirty(i) ? " •" : ""),
            String(i),
            false,
            i === s.slot,
          ),
      ),
    );
    $("slot").disabled = !!job;
    screen.inert = !!job;
    $("actions").inert = !!job;
  }
  function edit() {
    if (!pending && !sending) alertUser();
    pending = true;
    mark();
  }
  const round = Math.round,
    clamp = (n, a, b) => Math.min(b, Math.max(a, n));
  function gain(x, c, m = s.mode) {
    let t = clamp((x - c.knee) / (c.top - c.knee), 0, 1),
      p = m ? 0 : c.mix / 100;
    return c.lo + ((m ? c.drag : c.hi) - c.lo) * (t * (1 - p) + p * t * t * (3 - 2 * t));
  }
  function chart() {
    const g = $("graph");
    if (!g || !g.clientWidth) return;
    const w = g.clientWidth,
      H = g.clientHeight,
      pad = 40,
      W = w - pad - 17,
      Y = H - 29,
      T = 16,
      R = Y - T,
      unit = 150;
    const X = (a) => pad + (W * a) / 10000,
      F = (a) => Y - (R * a) / unit;
    const path = (c) =>
      Array.from(
        { length: 101 },
        (_, i) => (i ? "L" : "M") + X(i * 100).toFixed(1) + " " + F(gain(i * 100, c)).toFixed(1),
      ).join("");
    let a =
      '<defs><linearGradient id="fu-shade" x2="0" y2="1"><stop stop-color="var(--ac)" stop-opacity=".18"/><stop offset="1" stop-color="var(--ac)" stop-opacity=".015"/></linearGradient></defs>';
    const txt = (x, y, t, anchor = "middle", fill = "var(--sub)") =>
      '<text x="' +
      x +
      '" y="' +
      y +
      '" font-size="11" text-anchor="' +
      anchor +
      '" fill="' +
      fill +
      '">' +
      t +
      "</text>";
    const axis = (x, y, u, z) =>
      '<path d="M' +
      x +
      " " +
      y +
      "L" +
      u +
      " " +
      z +
      '" fill="none" stroke="var(--line)" stroke-width=".75"/>';
    [0, 50, 100, 150].forEach((k) => {
      a += txt(pad - 8, F(k) + 4, k + "%", "end") + axis(pad, F(k), X(10000), F(k));
    });
    (w < 385 ? [0, 2500, 5000, 7500, 10000] : [0, 2000, 4000, 6000, 8000, 10000]).forEach((k) => {
      a += txt(X(k), H - 7, k.toLocaleString("en-US"));
    });
    const d = path(v());
    a += '<path d="' + d + "L" + X(10000) + " " + Y + "H" + pad + 'Z" fill="url(#fu-shade)"/>';
    if (dirty(s.slot))
      a +=
        '<path d="' +
        path(saved()) +
        '" stroke="var(--sub)" stroke-dasharray="5 5" stroke-width="1.6" fill="none"/>';
    a += '<path d="' + d + '" stroke="var(--ac)" fill="none" stroke-width="3" stroke-linecap="round"/>';
    const z = gain(speed, v()),
      xx = X(speed),
      yy = F(z),
      lx = clamp(xx, pad + 29, w - 33),
      ly = yy < 43 ? yy + 23 : yy - 24;
    a +=
      '<path d="M' +
      xx +
      " " +
      yy +
      "V" +
      Y +
      '" stroke="var(--ac)" stroke-opacity=".5" stroke-dasharray="3 3"/><circle cx="' +
      xx +
      '" cy="' +
      yy +
      '" r="6" fill="var(--ac)" stroke="var(--box)" stroke-width="2.5"/>';
    a +=
      '<rect x="' +
      (lx - 25) +
      '" y="' +
      (ly - 12) +
      '" rx="10" width="50" height="24" fill="var(--solid)"/>' +
      txt(lx, ly + 4, round(z) + "%", "middle", "var(--on)");
    [
      ["knee", "lo"],
      ["top", s.mode ? "drag" : "hi"],
    ].forEach(([xx, zz], i) => {
      a +=
        '<g data-dot="' +
        i +
        '" transform="translate(' +
        X(v()[xx]) +
        " " +
        F(v()[zz]) +
        ')"><circle r="6" fill="var(--box)" stroke="var(--ac)" stroke-width="2.5"/><circle r="15" fill="transparent"/></g>';
    });
    g.innerHTML = a;
    $("speed").textContent = speed.toLocaleString("en-US");
    $("past").hidden = !dirty(s.slot);
  }
  function change(key, n) {
    let a = v();
    a[key] = n;
    if (key === "lo") {
      a.hi = Math.max(n, a.hi);
      a.drag = Math.max(n, a.drag);
    }
    if (key === "hi" || key === "drag") a[key] = Math.max(a.lo, n);
    scrub();
    chart();
    showGroups();
    edit();
  }
  function curve() {
    screen.innerHTML =
      panel(
        line(h("增益曲线"), sw("mode", ["移动", "拖拽"])) +
          '<svg id="fu-graph" role="img" aria-label="速度和增益曲线，可用下方滑杆调整"></svg>' +
          '<div class="fu-between fu-caption"><span id="fu-past"><i></i>已保存</span><span>预览速度　<strong id="fu-speed"></strong> 单位/秒</span></div>',
      ) +
      panel(
        (s.mode ? ["lo", "drag"] : ["lo", "hi", "mix"]).map(slider).join("") +
          "<details " +
          (s.more ? "open" : "") +
          "><summary>高级设置</summary>" +
          ["knee", "top"].map(slider).join("") +
          "</details>",
        "fu-knobs",
      );
    const disclosure = q("details");
    disclosure.ontoggle = () => {
      if (disclosure.isConnected && !!s.more !== disclosure.open) {
        s.more = disclosure.open;
      }
    };
    const g = $("graph");
    function at(e) {
      const r = g.getBoundingClientRect(),
        x = clamp(round(((e.clientX - r.left - 40) / (r.width - 57)) * 100) * 100, 0, 10000),
        y = clamp(round(((r.bottom - 29 - e.clientY) / (r.height - 45)) * 150), 0, 140);
      if (grab !== null) {
        const z = grab ? (s.mode ? "drag" : "hi") : "lo",
          k = grab ? "top" : "knee";
        v()[k] = clamp(x, opts[k][1], opts[k][2]);
        change(z, clamp(y, opts[z][1], opts[z][2]));
      } else {
        speed = x;
        chart();
      }
    }
    g.onpointerdown = (e) => {
      const d = e.target.closest("[data-dot]");
      grab = d ? +d.dataset.dot : null;
      g.setPointerCapture(e.pointerId);
      if (!d) at(e);
    };
    g.onpointermove = (e) => {
      if (grab !== null || !e.target.closest("[data-dot]")) at(e);
    };
    g.onlostpointercapture = () => {
      grab = null;
    };
    scrub();
    chart();
  }
  function taps() {
    const toggle = (name, k) =>
      '<label class="fu-item">' +
      name +
      '<input type="checkbox" data-field="' +
      k +
      '" ' +
      (v()[k] ? "checked" : "") +
      "></label>";
    const tap = (name, k) =>
      item(
        name,
        '<select data-field="' +
          k +
          '" aria-label="' +
          name +
          '">' +
          ["关闭", "鼠标左键", "鼠标右键", "鼠标中键"]
            .map(
              (t, i) =>
                '<option value="' + i + '" ' + (v()[k] === i ? "selected" : "") + ">" + t + "</option>",
            )
            .join("") +
          "</select>",
      );
    screen.innerHTML =
      '<div class="fu-cols">' +
      panel(
        h("轻触与拖拽") +
          tap("单指轻触", "one") +
          tap("双指轻触", "two") +
          toggle("轻触拖拽", "hold") +
          '<div class="fu-stack" style="margin-top:16px" id="fu-hold">' +
          slider("time") +
          slider("release") +
          "<small>轻触后按住并移动可拖拽，拖拽始终按住左键。关闭单指轻触后暂停拖拽。</small>" +
          "</div>",
      ) +
      panel(
        h("双指滚动") +
          toggle("开启滚动", "scroll") +
          '<div id="fu-scroll">' +
          toggle("水平自然滚动", "x") +
          toggle("垂直自然滚动", "y") +
          '<div style="margin-top:16px">' +
          slider("div") +
          "<small>除数越小，滚动越快。</small>" +
          "</div></div>",
      ) +
      "</div>";
    scrub();
    showGroups();
  }

  function showGroups() {
    if (!$("hold")) return;
    q("[data-field=hold]").disabled = !v().one;
    $("hold").hidden = !v().hold || !v().one;
    $("scroll").hidden = !v().scroll;
  }
  const keys = [
    "Tab",
    "Q",
    "W",
    "E",
    "R",
    "T",
    "Y",
    "U",
    "I",
    "O",
    "P",
    "⌫",
    "Esc",
    "A",
    "S",
    "D",
    "F",
    "G",
    "H",
    "J",
    "K",
    "L",
    ";",
    "'",
    "⇧",
    "Z",
    "X",
    "C",
    "V",
    "B",
    "N",
    "M",
    ",",
    ".",
    "/",
    "⇧",
    "Ctrl",
    "Win",
    "Alt",
    "␣",
    "Nav",
    "左",
    "中",
    "右",
    "Code",
    "↵",
    "Fn",
    "−",
    "=",
  ];
  function board(mini = false) {
    let a =
      '<svg viewBox="' +
      (mini ? "-16 -20 848 308" : "0 0 816 261") +
      '" class="fu-kbd" role="img" aria-label="Futaba 49 键与中央触控板">';
    if (mini)
      a +=
        '<defs><linearGradient id="fu-metal" x2="0.12" y2="1"><stop stop-color="#fdfdff"/><stop offset=".25" stop-color="#d0d3d9"/><stop offset="1" stop-color="#b4b8c1"/></linearGradient><linearGradient id="fu-caps" x2="0" y2="1"><stop stop-color="#fff"/><stop offset="1" stop-color="#eceef1"/></linearGradient></defs><path d="M0 61Q0 36 25 32L160 -5Q176 -10 199 -6L310 8 327 -3H489L506 8 617 -6Q640 -10 656 -5L791 32Q816 36 816 61V177Q816 196 795 198L769 200Q766 229 739 229L633 235 548 262Q510 270 499 239L480 222H336L317 239Q306 270 268 262L183 235 77 229Q50 229 47 200L21 198Q0 196 0 177Z" fill="url(#fu-metal)" stroke="#9da1ab" stroke-width="4"/>';
    a +=
      '<rect x="330" y="83" width="156" height="122" rx="13" stroke="' +
      (mini ? "#989ea7" : "var(--line)") +
      '" stroke-width="3" fill="' +
      (mini ? "#e7e9ec" : "var(--bg)") +
      '"/><path d="M401 190h14" stroke="' +
      (mini ? "#a1a4ae" : "var(--sub)") +
      '" stroke-width="3" stroke-linecap="round"/>';
    keys.forEach((t, i) => {
      let x,
        y,
        angle = 0,
        c = i % 12;
      if (i < 36) {
        let r = Math.floor(i / 12);
        x = 34 + (c < 6 ? c * 48 : 508 + (c - 6) * 48);
        y = 28 + [41, 25, 12, 0, 7, 14, 14, 7, 0, 12, 25, 41][c] + r * 48;
        angle = c < 6 ? 5 : -5;
      } else {
        let j = i - 36;
        x = [81, 129, 181, 232, 284, 360, 408, 456, 532, 584, 635, 687, 735][j];
        y = [201, 192, 205, 212, 225, 36, 36, 36, 225, 212, 205, 192, 201][j];
        angle = [5, 5, 0, 7, 15, 0, 0, 0, -15, -7, 0, -5, -5][j];
      }
      const pct = round(mini ? 0 : 6 + (94 * counts[i]) / Math.max(1, ...counts)),
        fill = mini ? "url(#fu-caps)" : "color-mix(in srgb,var(--ac) " + pct + "%,var(--box))";
      a +=
        '<g data-key="' +
        i +
        '" transform="translate(' +
        x +
        " " +
        y +
        ") rotate(" +
        angle +
        ')"><rect x="-21" y="-21" rx="7" width="42" height="42" fill="' +
        fill +
        '" stroke="' +
        (mini ? "#969ba2" : i === s.choose ? "var(--ink)" : "var(--line)") +
        '" stroke-width="' +
        (mini || i === s.choose ? 2 : 1) +
        '"/>';
      if (mini) a += '<rect x="-4" y="-3" width="8" height="6" rx="2" fill="#babec4"/>';
      if (!mini)
        a +=
          '<text x="0" y="5" font-size="' +
          (t.length > 2 ? 13 : 16) +
          '" text-anchor="middle" font-weight="600" fill="' +
          (pct > 55 ? "var(--on)" : "var(--ink)") +
          '">' +
          t +
          "</text>";
      a += "</g>";
    });
    return a + "</svg>";
  }

  function heat() {
    if (!counts) {
      screen.innerHTML = panel("正在读取 49 个键位…");
      return;
    }
    const total = counts.reduce((a, b) => a + b, 0),
      left = counts.reduce((a, b, i) => a + ((i < 36 ? i % 12 < 6 : i < 41) ? b : 0), 0),
      mid = counts.slice(41, 44).reduce((a, b) => a + b);
    screen.innerHTML =
      panel(
        line(h("按键分布"), '<span class="fu-marker">本次开机 · 49 键</span>') +
          '<div id="fu-heat">' +
          board() +
          "</div>" +
          line(
            '<strong id="fu-keyinfo" aria-live="polite"></strong>',
            '<span class="fu-line"><small>少</small><i style="width:86px;height:8px;border-radius:5px;background:linear-gradient(90deg,var(--soft),var(--ac))"></i><small>多</small></span>',
          ),
      ) +
      stats([
        ["累计按键", total.toLocaleString("en-US"), "次"],
        ["左手", total === mid ? "—" : round((100 * left) / (total - mid)) + "%", "不含中央三键"],
        ["右手", total === mid ? "—" : 100 - round((100 * left) / (total - mid)) + "%", "不含中央三键"],
      ]);
    function info() {
      const i = s.choose;
      $("keyinfo").textContent =
        (i === 39 ? "空格" : keys[i]) +
        "　" +
        counts[i] +
        " 次 · " +
        ((counts[i] * 100) / (total || 1)).toFixed(1) +
        "%";
      all("#fu-heat g[data-key]").forEach((g) => {
        const r = g.querySelector("rect"),
          sel = Number(g.dataset.key) === i;
        r.setAttribute("stroke", sel ? "var(--ink)" : "var(--line)");
        r.setAttribute("stroke-width", sel ? "2" : "1");
      });
    }
    info();
    $("heat").onpointerover = (e) => {
      const t = e.target.closest("g[data-key]");
      if (t) {
        s.choose = +t.dataset.key;
        info();
      }
    };
    $("heat").onclick = $("heat").onpointerover;
  }

  function dash() {
    if (!info) {
      screen.innerHTML = panel("正在读取键盘状态…");
      return;
    }
    const { cpu, stack, battery, usb, active, ble, ms, at } = info;
    screen.innerHTML =
      stats([
        ["CPU 忙碌率", cpu < 0 ? "—" : (cpu / 10).toFixed(1) + "%", "两次采样间的估算值"],
        ["触控线程栈", stack < 0 ? "—" : stack + " B", "启动以来最小余量"],
        ["电池", battery > 100 ? "—" : battery + "%", "键盘估算值"],
      ]) +
      '<div class="fu-cols">' +
      panel(
        h("设备信息") +
          item("键盘", "Futaba Dev") +
          item("输出方式", usb ? "USB" : "蓝牙") +
          item("运行时间", Math.floor(ms / 3600000) + " 小时 " + (Math.floor(ms / 60000) % 60) + " 分") +
          item("当前预设", escaped(v().name)) +
          item("调参接口", "USB · FT1"),
      ) +
      panel(
        h("蓝牙设备") +
          ble
            .map((val, i) =>
              item(
                "槽位 " + (i + 1),
                "<span " +
                  (i === active ? 'class="fu-marker"' : "") +
                  ">" +
                  (i === active ? "当前 · " : "") +
                  ["未配对", "已配对", "已连接"][val] +
                  "</span>",
              ),
            )
            .join(""),
      ) +
      "</div><small>上次采样于 " +
      at +
      "。线程栈余量仅反映触控工作队列。</small>";
  }
  function updateInfo(data) {
    const [ms, cpu, stack, battery, usb, active, ...ble] = Futaba.numbers(data, 11);
    Futaba.check(
      ms >= 0 &&
        cpu >= -1 &&
        cpu <= 1000 &&
        battery >= 0 &&
        active >= 0 &&
        active < 5 &&
        ble.every((v) => v >= 0 && v <= 2),
    );
    info = { ms, cpu, stack, battery, usb, active, ble, at: new Date().toLocaleTimeString() };
    $("percent").textContent = battery <= 100 ? battery + "%" : "—";
    $("charge").setAttribute("width", battery <= 100 ? (20 * battery) / 100 : 0);
    q(".fu-bat").hidden = false;
    if (s.page === 0) dash();
  }

  let frames = [],
    lastBatch = 0,
    missed = 0;
  function clearTrace() {
    frames = [];
    lastBatch = 0;
    missed = 0;
    nextTrace = 0;
  }
  function scope() {
    screen.innerHTML =
      panel(line(h("触控板"), sw("pad", ["相对轨迹", "绝对触点"])) + '<div id="fu-live"></div>') +
      '<div id="fu-sampling"></div>' +
      '<div class="fu-bottom">' +
      (s.pad
        ? "按需读取最多两个触点。离开此视图即停止额外读取。"
        : "轨迹采用同一比例显示调速前后的移动。系统鼠标加速可能进一步改变屏幕上的位移。") +
      "</div>";
    $("live").innerHTML =
      '<div class="fu-pads"><svg id="fu-trace" viewBox="0 0 560 230"></svg></div>' +
      line(
        s.pad
          ? '<span class="fu-marker" id="fu-fingers">等待触点</span>'
          : '<div class="fu-legend"><span><i class="raw"></i>原始位移</span><span><i></i>固件输出</span></div>',
        '<small id="fu-coords">正在订阅…</small>',
      );
  }
  function relative() {
    // Integrate both paths at identical scale, skipping gaps between strokes.
    const lines = [[], []],
      points = [];
    let minX = 0,
      maxX = 0,
      minY = 0,
      maxY = 0;
    let start = frames.length - 1;
    while (start >= 0 && !frames[start].dt) start--;
    if (start < 0) return "";
    while (start > 0 && frames[start - 1].dt) start--;
    for (let which = 0; which < 2; which++) {
      let x = 0,
        y = 0;
      lines[which].push([0, 0]);
      for (const f of frames.slice(start)) {
        if (!f.dt) break;
        x += which ? f.ox : f.x;
        y += which ? f.oy : f.y;
        minX = Math.min(minX, x);
        maxX = Math.max(maxX, x);
        minY = Math.min(minY, y);
        maxY = Math.max(maxY, y);
        lines[which].push([x, y]);
      }
      points.push([x, y]);
    }
    const k = Math.min(2, 516 / Math.max(1, maxX - minX), 190 / Math.max(1, maxY - minY));
    const X = (x) => 280 + (x - (maxX + minX) / 2) * k,
      Y = (y) => 115 + (y - (maxY + minY) / 2) * k;
    return lines
      .map((l, i) => {
        const color = i ? "var(--ac)" : "var(--sub)";
        return (
          '<polyline points="' +
          l.map(([x, y]) => X(x) + "," + Y(y)).join(" ") +
          '" fill="none" stroke="' +
          color +
          '" stroke-linejoin="round" stroke-width="2.5" ' +
          (i ? "" : 'stroke-dasharray="5 4"') +
          "/>" +
          '<circle cx="' +
          X(points[i][0]) +
          '" cy="' +
          Y(points[i][1]) +
          '" r="4" fill="' +
          color +
          '"/>'
        );
      })
      .join("");
  }
  function drawTrace(data) {
    const [drops, width, height, ...values] = Futaba.numbers(data, data.length);
    Futaba.check(data.length >= 3 && values.length % 14 === 0 && values.length <= 168);
    const now = performance.now();
    if (values.length) {
      if (now - lastBatch > 800) frames = [];
      lastBatch = now;
    }
    for (let i = 0; i < values.length; i += 14) {
      const [ms, x, y, ox, oy, speed, dt, cycle, num, flags, x1, y1, x2, y2] = values.slice(i, i + 14);
      frames.push({
        ms,
        x,
        y,
        ox,
        oy,
        speed,
        dt,
        cycle,
        num,
        flags,
        xy: [
          [x1, y1],
          [x2, y2],
        ],
      });
      if (flags & 1) missed++;
    }
    const f = frames.at(-1);
    if (!f || now - lastBatch > 800) {
      $("coords").textContent = "等待采样 · 可按键唤醒触控板";
      $("trace").innerHTML = "";
      $("sampling").replaceChildren();
      if ($("fingers")) $("fingers").textContent = "等待触点";
      return;
    }
    frames = frames.filter((p) => (f.ms - p.ms) >>> 0 < 3000).slice(-240);
    const recent = frames.filter((p) => (f.ms - p.ms) >>> 0 <= 1000);
    const elapsed = (f.ms - recent[0].ms) >>> 0;
    const delta = elapsed && recent.length > 1 ? elapsed / (recent.length - 1) : 0;
    if (s.pad) {
      const labels = [];
      $("trace").innerHTML = f.xy
        .map(([x, y], i) => {
          if (!(f.flags & (2 << i))) return "";
          labels.push("(" + x + ", " + y + ")");
          if (!width || !height) return "";
          const cx = 18 + 524 * clamp(x / width, 0, 1),
            cy = 18 + 194 * clamp(y / height, 0, 1);
          const color = i ? "#a35ae4" : "var(--ac)";
          return (
            '<circle cx="' +
            cx +
            '" cy="' +
            cy +
            '" r="17" fill="' +
            color +
            '" opacity=".17"/><circle cx="' +
            cx +
            '" cy="' +
            cy +
            '" r="8" fill="' +
            color +
            '"/>'
          );
        })
        .join("");
      $("fingers").textContent = f.num ? f.num + " 指触摸" : "未触摸";
      $("coords").textContent = (!width || !height ? "等待坐标范围　" : "") + (labels.join("　") || "—");
    } else {
      $("trace").innerHTML = relative();
      $("coords").textContent = "本帧　" + f.x + ", " + f.y + " → " + f.ox + ", " + f.oy;
    }
    $("sampling").innerHTML =
      stats([
        ["实收采样率", delta ? (1000 / delta).toFixed(1) + " Hz" : "—", "最近 1 秒"],
        ["平均间隔", delta ? delta.toFixed(1) + " ms" : "—", "芯片周期 " + f.cycle + " ms"],
        ["手指速度", f.dt ? f.speed : "—", "单位/秒"],
      ]) +
      '<small style="margin-top:12px">芯片超时标记 ' +
      missed +
      " 次　队列丢帧 " +
      drops +
      " 次　调速间隔 " +
      (f.dt ? f.dt + " ms" : "—") +
      "</small>";
  }
  function presets() {
    screen.innerHTML =
      s.draft
        .map(
          (p, i) =>
            '<div class="fu-preset" data-here="' +
            (s.slot === i) +
            '"><div><strong><b>0' +
            (i + 1) +
            "</b>" +
            escaped(p.name) +
            (dirty(i) ? " · 未保存" : "") +
            "</strong><small>增益 " +
            p.lo +
            "% – " +
            p.hi +
            "%　曲线 " +
            p.mix +
            "%" +
            (s.boot === i ? "　开机使用" : "") +
            '</small></div><span class="fu-key">NAV + FN + ' +
            letters[i] +
            "</span>" +
            button("select", s.slot === i ? "调节" : "切换", 'data-n="' + i + '"') +
            "</div>",
        )
        .join("") +
      panel(
        line(
          '<label for="fu-name">当前名称</label>',
          '<div class="fu-line"><input id="fu-name" maxlength="24">' +
            button("rename", "重命名") +
            "</div>",
        ) +
          '<div style="height:15px"></div>' +
          line(
            "<small>仅操作当前预设 · 导入后需手动保存</small>",
            '<div class="fu-line">' +
              button("import", "导入 JSON") +
              button("export", "导出 JSON") +
              "</div>",
          ),
      ) +
      "<small>按住 NAV + FN，再按 Y、U、I、O、P 选择预设 1 至 5。只有保存当前预设才会改变开机选择。</small>";
    $("name").value = v().name;
    $("name").onkeydown = (e) => {
      if (e.key === "Enter" && !e.isComposing) q("[data-do=rename]").click();
    };
  }
  function render() {
    grab = null;
    q("h1").textContent = s.on ? titles[s.page] : "Futaba 控制中心";
    $("connect").innerHTML = s.on ? '<i class="fu-dot"></i>USB 已连接' : "USB 未连接";
    $("connect").title = s.on ? "断开控制台连接" : "连接 USB";
    $("connect").disabled = connecting || !navigator.serial;
    all("nav button").forEach((b, i) => {
      b.setAttribute("aria-pressed", s.on && s.page === i);
      b.disabled = !s.on;
    });
    $("slot").parentElement.hidden = !s.on;
    q(".fu-bat").hidden = !s.on || !info;
    $("actions").hidden = !s.on || ![1, 2, 5].includes(s.page);
    screen.inert = false;
    if (!s.on) {
      const help = navigator.serial
        ? "用 USB 数据线连接键盘，选择 Futaba Dev 对应的串口。首次使用请先刷入支持调参的固件。"
        : "此环境不支持 Web Serial。请在桌面版 Chrome 或 Edge 中打开，或通过 localhost 访问。";
      screen.innerHTML =
        panel(
          '<div class="fu-hero">' +
            board(true).replaceAll("fu-metal", "hero-metal").replaceAll("fu-caps", "hero-caps") +
            "</div>" +
            h("连接 Futaba Dev") +
            "<small>" +
            help +
            "</small>" +
            button(
              "connect",
              connecting ? "正在连接…" : "连接 USB",
              "class=fu-main " + (connecting || !navigator.serial ? "disabled" : ""),
            ),
          "fu-error",
        ) + "<small>配置保存在键盘上。网页只通过授权的 USB 串口读取和修改设置。</small>";
    } else {
      [dash, curve, taps, scope, heat, presets][s.page]();
      mark();
    }
  }

  // Serialize exchanges and coalesce slider updates. A new revision observed
  // while a request is in flight invalidates all queued host edits.
  async function pull(device) {
    const snapshot = Futaba.snapshot(await device.request("GET"));
    if (device !== link) return;
    Object.assign(s, snapshot, { on: true });
    pending = sending = false;
    job = null;
    clearTrace();
    render();
  }
  async function connect() {
    if (link || connecting) return;
    alertUser();
    connecting = true;
    render();
    const device = (link = new Futaba.SerialLink((e) => disconnect(device, e.message)));
    try {
      await device.open();
      await pull(device);
      if (link === device) {
        connecting = false;
        $("connect").disabled = false;
      }
    } catch (e) {
      let hint = e.reason ? "固件不支持 FT1，请更新 Futaba Dev。" : e.message;
      if (e.name === "NotFoundError") hint = "未选择串口。请确认固件已更新，并使用可传输数据的 USB 线。";
      if (e.name === "NetworkError" || e.name === "InvalidStateError")
        hint = "无法打开串口。请关闭其他占用串口的网页或串口工具再试。";
      await disconnect(device, hint);
    }
  }
  async function disconnect(device, reason = "") {
    if (!device || device !== link) return;
    link = null;
    connecting = true;
    s.on = false;
    pending = sending = busy = false;
    job = null;
    counts = info = null;
    nextInfo = nextHeat = tracing = 0;
    s.pad = 0;
    clearTrace();
    render();
    alertUser(reason);
    await device.close();
    connecting = false;
    render();
  }
  function schedule(op, id) {
    if (!s.on || job) return;
    job = { op, id };
    alertUser();
    mark();
  }
  const traceMode = () => (!document.hidden && s.page === 3 ? s.pad + 1 : 0);
  async function tick() {
    if (!link || !s.on || busy) return;
    const now = performance.now(),
      mode = traceMode(),
      device = link;
    let op, cmd, target;
    if (pending) {
      op = "SET";
      cmd = "SET " + s.slot + " " + s.rev + " " + Futaba.encode(v());
      sending = true;
      pending = false;
    } else if (job && job.op !== "CLOSE") {
      op = job.op;
      target = job.id;
      cmd = op + " " + s.slot + " " + s.rev + (op === "USE" ? " " + target : "");
    } else if (job || (!mode && tracing)) {
      if (!tracing) return disconnect(device);
      op = "TRACE";
      cmd = "TRACE 0";
      target = 0;
    } else if (!document.hidden && now >= nextInfo) {
      cmd = op = "INFO";
      nextInfo = now + 1000;
    } else if (!document.hidden && s.page === 4 && now >= nextHeat) {
      cmd = op = "HEAT";
      nextHeat = now + 900;
    } else if (mode && (mode !== tracing || now >= nextTrace)) {
      op = "TRACE";
      cmd = "TRACE " + mode;
      target = mode;
      nextTrace = now + 60;
    } else return;
    busy = true;
    try {
      const response = await device.request(cmd);
      if (device !== link) return;
      const mutation = ["SET", "SAVE", "USE"].includes(op);
      const expectedSlot = op === "USE" ? target : s.slot;
      const expectedRev = (s.rev + Number(mutation)) >>> 0;
      if (op === "TRACE") tracing = target;
      if (response.slot !== expectedSlot || response.rev !== expectedRev) {
        const conflict = mutation || pending || job;
        await pull(device);
        alertUser(conflict ? "键盘上的预设已变化，已重新读取。请核对当前设置。" : "");
        return;
      }
      s.rev = response.rev;
      switch (op) {
        case "SET":
          sending = false;
          mark();
          chart();
          break;
        case "USE":
          s.slot = target;
          job = null;
          render();
          break;
        case "SAVE":
          s.keep[s.slot] = { ...v() };
          s.boot = s.slot;
          job = null;
          if (s.page === 5) presets();
          mark("已保存到键盘");
          chart();
          break;
        case "INFO":
          updateInfo(response.data);
          break;
        case "HEAT":
          counts = Futaba.numbers(response.data, 49);
          Futaba.check(counts.every((n) => n >= 0));
          if (s.page === 4) heat();
          break;
        case "TRACE":
          if (target && target === traceMode()) drawTrace(response.data);
          break;
      }
    } catch (e) {
      if (device !== link) return;
      if (e.reason === "FLASH") {
        job = null;
        mark();
        alertUser("写入失败。试调值仍然有效，上次保存的设置未更改。请重试。");
      } else if (["STALE", "RANGE"].includes(e.reason)) {
        try {
          await pull(device);
          alertUser(
            e.reason === "STALE"
              ? "预设已切换，已重新读取键盘设置。"
              : "键盘拒绝了参数，已重新读取当前值。",
          );
        } catch (err) {
          await disconnect(device, err.message);
        }
      } else await disconnect(device, e.message);
    } finally {
      if (device === link) busy = false;
    }
  }
  function preview(p) {
    s.draft[s.slot] = Futaba.validate(p);
    edit();
    render();
  }
  const file = document.getElementById("preset-file");
  let importing;
  file.onchange = async () => {
    const input = file.files[0],
      origin = importing;
    if (!input) return;
    try {
      Futaba.check(input.size <= 4096, "预设文件过大。");
      const p = Futaba.importJSON(await input.text());
      Futaba.check(
        origin.device === link && s.on && !job && origin.slot === s.slot && origin.rev === s.rev,
        "预设已变化，请重新选择文件。",
      );
      preview(p);
    } catch (e) {
      alertUser(e instanceof SyntaxError ? "无法读取 JSON 文件。" : e.message);
    }
  };
  function download() {
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([Futaba.exportJSON(v())], { type: "application/json" }));
    a.download = "Futaba-" + (s.slot + 1) + ".json";
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 2000);
  }
  el.addEventListener("input", (e) => {
    const k = e.target.dataset.field;
    if (!k || !s.on || job) return;
    change(k, e.target.type === "checkbox" ? e.target.checked : +e.target.value);
  });
  $("slot").onchange = () => {
    const target = +$("slot").value;
    if (target !== s.slot) schedule("USE", target);
  };
  el.addEventListener("click", (e) => {
    const b = e.target.closest("button[data-do]");
    if (!b || b.disabled) return;
    const action = b.dataset.do,
      i = +b.dataset.n;
    if (action === "connect") return s.on ? schedule("CLOSE") : connect();
    if (!s.on || job) return;
    switch (action) {
      case "page":
        alertUser();
        if (s.page === 3 || i === 3) {
          clearTrace();
          s.pad = 0;
        }
        s.page = i;
        nextHeat = nextInfo = 0;
        break;
      case "mode":
        s.mode = i;
        break;
      case "pad":
        if (s.pad === i) return;
        s.pad = i;
        clearTrace();
        break;
      case "default":
        return preview({ ...s.defaults, name: v().name });
      case "undo":
        return preview({ ...saved() });
      case "save":
        return schedule("SAVE");
      case "select":
        if (i !== s.slot) return schedule("USE", i);
        s.page = 1;
        break;
      case "rename":
        try {
          preview({ ...v(), name: $("name").value.trim() });
        } catch (err) {
          alertUser(err.message);
        }
        return;
      case "import":
        importing = { device: link, slot: s.slot, rev: s.rev };
        file.value = "";
        file.click();
        return;
      case "export":
        return download();
    }
    render();
  });
  document.addEventListener("visibilitychange", () => {
    nextInfo = nextHeat = 0;
    clearTrace();
    if (s.on && s.page === 3) scope();
    tick();
  });
  $("mini").innerHTML = board(true);
  render();
  new ResizeObserver(chart).observe(screen);
  setInterval(tick, 25);
})();
