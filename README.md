# Docker optimization workshop

This repo has a small working API inside a deliberately **bad** Docker image.

**Your challenge:** make the image as **small** as possible and make it
**build and start as fast** as possible, without breaking the API.

## 1. Run the bad version

You need Docker Desktop (or Docker Engine), Git and curl. You don't need Node.

```sh
git clone https://github.com/joshnguyensoftware/docker-workshop-intern-2026.git
cd docker-workshop-intern-2026
docker compose -f docker-compose.starter.yml up --build -d
curl http://localhost:3000/health
curl http://localhost:3000/items
curl -X POST http://localhost:3000/items -H 'Content-Type: application/json' -d '{"name":"test"}'
docker compose -f docker-compose.starter.yml down
```

If port 3000 is busy, use another port, e.g. `export WORKSHOP_PORT=3001`.

## 2. Measure the baseline

Run [`measure.sh`](measure.sh) and write the numbers down. They're what
you're trying to beat.

```sh
./measure.sh starter
```

It measures:

- **Image size**
- **Clean build time:** a build with no cache
- **Rebuild after a code change:** it temporarily adds a comment to
  `app/src/server.ts`, rebuilds, then puts the file back
- **Startup time:** from `docker run` until `/health` returns HTTP 2xx.
  If the health check doesn't pass within 30 seconds of starting the
  container, the script exits nonzero without reporting benchmark results.

Stop the compose app first (`docker compose -f docker-compose.starter.yml down`),
or pick a free port: `PORT=3005 ./measure.sh starter`.

Use `docker history docker-workshop:starter` to see which layers are big.

## 3. Optimize it

`Dockerfile.optimised` and `docker-compose.optimised.yml` start as copies of
the starter files. Leave the starter files alone and edit the optimised ones.

After each change, measure again and compare with the starter:

```sh
./measure.sh optimised
```

Change one thing at a time so you can see what helped.

Things to look into:

- **Base image:** the starter uses `node:24` (full Debian with build tools).
  Try `node:24-slim` and `node:24-alpine`. How much smaller is each?
- **Multistage build:** TypeScript and type definitions are only needed to
  *compile* the app. Build in one stage, then copy only `dist/` and production
  dependencies (`npm ci --omit=dev`) into a clean final stage.

Can you use AI, Google to find other optimisation methods? share it to the group


## Reference solution (`Dockerfile.optimised`)

- **App:** Express removed — the API uses `node:http` directly, so there are
  zero runtime dependencies. Only TypeScript and `@types/node` remain (build only).
- **Build stage** (`node:24-alpine`): lockfile copied first and `npm ci` uses a
  BuildKit cache mount, so code changes only re-run `tsc`.
- **Runtime stage** (`scratch`): just Alpine's `node` binary, the shared
  libraries it links (from `ldd`), ICU data and the compiled `server.mjs`.
  No shell, npm, package manager or source. Runs as non-root (uid 65534).
- **`.dockerignore`** allowlists only the files the build needs.

| | Starter | Optimised |
|---|---|---|
| Image size | 1.67GB | 99.6MB (28.3MB compressed) |
| Clean build | 31.7s | 6.8s |
| Rebuild after code change | 3.7s | 2.3s |
| Startup | 0.39s | 0.32s |
