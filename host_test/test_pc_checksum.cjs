const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const { webcrypto } = require("node:crypto");

async function test(surface) {
  const root = path.join(__dirname, "..", surface);
  const html = fs.readFileSync(path.join(root, "index.html"), "utf8");
  const code = html.slice(html.indexOf("  const W = window.BIP39_WORDS"), html.indexOf("  const PSETS"));
  const elements = {};
  const $ = id => elements[id] ||= {
    children: [], checked: true, set textContent(value) { this.text = value; this.children = []; },
    appendChild(child) { this.children.push(child); }
  };
  let total = 12, mode = "w";
  const context = vm.createContext({
    window: {}, crypto: webcrypto, $, vkUpdate() {},
    document: {
      querySelector: query => ({value: query.includes("vkmode") ? mode : total}),
      createElement: () => ({})
    }
  });
  vm.runInContext(fs.readFileSync(path.join(root, "bip39-en.js"), "utf8"), context);
  vm.runInContext(code + "\nglobalThis.test = { W, vk, validLastWords, checksumOk, numberPrefixPossible, addWord, vkRender };", context);
  const t = context.test;
  for (total of [12, 24]) {
    for (const prefix of [Array(total - 1).fill("abandon"), Array.from({length: total - 1}, (_, i) => t.W[(i * 67 + 31) % 2048])]) {
      t.vk.words = prefix.slice(); t.vk.cur = ""; t.vk.order = null;
      mode = "w";
      await t.vkRender();
      const allowed = Array.from(t.vk.lastAllowed);
      assert.equal(allowed.length, total === 12 ? 128 : 8);
      assert.equal(new Set(allowed).size, allowed.length);
      const results = await Promise.all(t.W.map(w => t.checksumOk([...prefix, w])));
      assert.deepEqual(allowed.slice().sort(), Array.from(t.W.filter((_, i) => results[i])).sort());
      const invalid = t.W.find(w => !allowed.includes(w));
      t.addWord(invalid);
      assert.equal(t.vk.words.length, total - 1);
      mode = "n"; t.vk.cur = ""; t.vk.order = null;
      await t.vkRender();
      const numbers = allowed.map(w => t.W.indexOf(w) + 1);
      const firstDigits = $("vkKeys").children.map(b => b.textContent).sort();
      assert.deepEqual(firstDigits, Array.from("0123456789").filter(d => numbers.some(n =>
        [1, 2, 3, 4].some(len => String(n).padStart(len, "0").startsWith(d)))));
      t.vk.cur = String(t.W.indexOf(invalid) + 1);
      await t.vkRender();
      assert.equal($("vkSugg").children.length, 0);
      t.vk.cur = String(numbers[0]);
      await t.vkRender();
      assert.equal($("vkSugg").children.length, 1);
      $("vkSugg").children[0].onclick();
      await t.vkRender();
      assert.equal(t.vk.ok, true);
    }
  }
  console.log(surface + ": valid final words, numeric filtering and final checksum verified");
}

(async () => {
  await test("docs");
  await test("installer");
})().catch(error => { console.error(error); process.exitCode = 1; });
