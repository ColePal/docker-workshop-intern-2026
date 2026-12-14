import assert from "node:assert/strict";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { once } from "node:events";
import test from "node:test";

test("API validates requests, persists items, and reports corrupt storage without overwriting it", async (t) => {
  const dir = mkdtempSync(join(tmpdir(), "docker-workshop-test-"));
  process.env.DATA_DIR = dir;
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  const { app } = await import("../dist/server.js");
  const server = app.listen(0, "127.0.0.1");
  t.after(() => new Promise((resolve, reject) => {
    server.close((error) => error ? reject(error) : resolve());
  }));
  await once(server, "listening");
  const base = `http://127.0.0.1:${server.address().port}`;
  const post = (body) => fetch(`${base}/items`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });

  assert.equal((await (await fetch(`${base}/health`)).json()).status, "ok");
  assert.deepEqual(await (await fetch(`${base}/items`)).json(), []);
  for (const name of [" ", 42, "a".repeat(201)]) {
    assert.equal((await post({ name })).status, 400);
  }
  const response = await post({ name: "  Workshop item  " });
  assert.equal(response.status, 201);
  const item = await response.json();
  assert.equal(item.name, "Workshop item");
  assert.ok(item.id);
  assert.deepEqual(await (await fetch(`${base}/items`)).json(), [item]);
  assert.deepEqual(JSON.parse(readFileSync(join(dir, "items.json"), "utf8")), [item]);

  const malformed = await fetch(`${base}/items`, {
    method: "POST", headers: { "Content-Type": "application/json" }, body: "{",
  });
  assert.equal(malformed.status, 400);
  assert.equal((await post({ name: "a".repeat(11 * 1024) })).status, 413);
  writeFileSync(join(dir, "items.json"), "corrupt");
  assert.equal((await fetch(`${base}/items`)).status, 500);
  assert.equal((await post({ name: "Must not overwrite" })).status, 500);
  assert.equal(readFileSync(join(dir, "items.json"), "utf8"), "corrupt");
});
