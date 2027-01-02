// Node 20+. The offline download and Pages use identical, self-contained HTML.
import { readFile, mkdir, writeFile } from "node:fs/promises";
const read = (name) => readFile(new URL(name, import.meta.url), "utf8");
let html = await read("index.html");
const css = await read("style.css");
html = html.replace(
  /<link rel="stylesheet" href="style.css"\s*\/?>/,
  () => "<style>\n" + css + "</style>",
);
for (const file of ["protocol.js", "app.js"]) {
  const js = await read(file);
  html = html.replace('<script src="' + file + '"></script>', () => "<script>\n" + js + "</script>");
}
if (/<script[^>]*\bsrc=|<link\b|@import|url\(https?:/i.test(html))
  throw Error("Unexpected external asset");
const out = new URL("../dist/", import.meta.url);
await mkdir(out, { recursive: true });
await writeFile(new URL("index.html", out), html);
