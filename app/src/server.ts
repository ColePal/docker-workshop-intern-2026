import { randomUUID } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, renameSync, writeFileSync } from "node:fs";
import { createServer, type IncomingMessage, type ServerResponse } from "node:http";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

type Item = { id: string; name: string };

const dataDir = process.env.DATA_DIR ?? join(process.cwd(), "data");
const dataFile = join(dataDir, "items.json");
const bodyLimit = 10 * 1024;
mkdirSync(dataDir, { recursive: true });
if (!existsSync(dataFile)) writeFileSync(dataFile, "[]\n");

class HttpError extends Error {
  constructor(readonly status: number) { super(); }
}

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

function send(res: ServerResponse, status: number, body: unknown) {
  res.writeHead(status, { "Content-Type": "application/json; charset=utf-8" }).end(JSON.stringify(body));
}

async function readJson(req: IncomingMessage): Promise<unknown> {
  if (!req.headers["content-type"]?.toLowerCase().startsWith("application/json")) return undefined;
  if (Number(req.headers["content-length"]) > bodyLimit) throw new HttpError(413);
  const chunks: Buffer[] = [];
  let size = 0;
  for await (const chunk of req as AsyncIterable<Buffer>) {
    size += chunk.length;
    if (size > bodyLimit) throw new HttpError(413);
    chunks.push(chunk);
  }
  try {
    return JSON.parse(Buffer.concat(chunks).toString("utf8"));
  } catch {
    throw new HttpError(400);
  }
}

async function handle(req: IncomingMessage, res: ServerResponse) {
  const path = (req.url ?? "/").split("?", 1)[0];
  if (path === "/health" && req.method === "GET") {
    return send(res, 200, { status: "ok", message: "Hello from the unoptimized starter!" });
  }
  if (path === "/items" && req.method === "GET") return send(res, 200, readItems());
  if (path === "/items" && req.method === "POST") {
    const body = await readJson(req);
    const name: unknown = (body as { name?: unknown } | null | undefined)?.name;
    if (typeof name !== "string" || !name.trim() || name.trim().length > 200) {
      return send(res, 400, { error: "name must be a non-empty string of at most 200 characters" });
    }
    const items = readItems();
    const item = { id: randomUUID(), name: name.trim() };
    items.push(item);
    // ponytail: synchronous JSON storage is for one tiny process; use SQLite for larger workloads.
    writeFileSync(`${dataFile}.tmp`, `${JSON.stringify(items, null, 2)}\n`);
    renameSync(`${dataFile}.tmp`, dataFile);
    return send(res, 201, item);
  }
  send(res, 404, { error: "Not found" });
}

export const app = createServer((req, res) => {
  handle(req, res).catch((error: unknown) => {
    const status = error instanceof HttpError ? error.status : 500;
    if (status === 500) console.error(error);
    if (status === 413) res.setHeader("Connection", "close");
    send(res, status, { error: status === 500 ? "Internal server error" : "Invalid JSON request body" });
  });
});

export function start() {
  const port = Number(process.env.PORT ?? 3000);
  app.listen(port, "0.0.0.0", () => {
    console.log(`Workshop API listening on port ${port}; data: ${dataFile}`);
  });
  for (const signal of ["SIGINT", "SIGTERM"]) process.once(signal, () => app.close(() => process.exit(0)));
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) start();
