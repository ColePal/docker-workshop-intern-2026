import express from "express";
import type { ErrorRequestHandler } from "express";
import { randomUUID } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, renameSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

type Item = { id: string; name: string };

const dataDir = process.env.DATA_DIR ?? join(process.cwd(), "data");
const dataFile = join(dataDir, "items.json");
mkdirSync(dataDir, { recursive: true });
if (!existsSync(dataFile)) writeFileSync(dataFile, "[]\n");

function readItems(): Item[] {
  const items: unknown = JSON.parse(readFileSync(dataFile, "utf8"));
  if (!Array.isArray(items) || !items.every((item) =>
    item !== null && typeof item === "object" &&
    typeof item.id === "string" && typeof item.name === "string"
  )) {
    throw new Error("Invalid items data");
  }
  return items;
}

export const app = express();
app.use(express.json({ limit: "10kb" }));
app.get("/health", (_req, res) => {
  res.json({ status: "ok", message: "Hello from the unoptimized starter!" });
});
app.get("/items", (_req, res) => {
  res.json(readItems());
});
app.post("/items", (req, res) => {
  const name: unknown = req.body?.name;
  if (typeof name !== "string" || !name.trim() || name.trim().length > 200) {
    res.status(400).json({ error: "name must be a non-empty string of at most 200 characters" });
    return;
  }
  const items = readItems();
  const item = { id: randomUUID(), name: name.trim() };
  items.push(item);
  // ponytail: synchronous JSON storage is for one tiny process; use SQLite for larger workloads.
  writeFileSync(`${dataFile}.tmp`, `${JSON.stringify(items, null, 2)}\n`);
  renameSync(`${dataFile}.tmp`, dataFile);
  res.status(201).json(item);
});

const handleError: ErrorRequestHandler = (error, _req, res, _next) => {
  console.error(error);
  const status = error.status === 400 || error.status === 413 ? error.status : 500;
  res.status(status).json({ error: status === 500 ? "Internal server error" : "Invalid JSON request body" });
};
app.use(handleError);

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  app.listen(Number(process.env.PORT ?? 3000), "0.0.0.0", () => {
    console.log(`Workshop API listening on port ${process.env.PORT ?? 3000}; data: ${dataFile}`);
  });
}
