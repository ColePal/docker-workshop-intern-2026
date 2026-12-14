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

- **App in C:** [`app/src/server.c`](app/src/server.c) is a dependency-free
  port of `server.ts` (which is kept only for the starter baseline). It speaks
  HTTP/1.1 with keep-alive and chunked bodies, uses a thread per connection,
  and has its own JSON parser/serializer that follows `JSON.parse`/`JSON.stringify` and
  `express.json()` rules (10kb limit, strict top-level, key order, number
  formatting, UTF-16 name length).
- **Build stage** (`alpine:3.23`): `tcc` + static musl compiles it in ~10ms
  into a ~115KB static binary. The toolchain layer doesn't depend on the
  source, and the apk cache mount survives `--no-cache` builds.
- **Final stage** (`scratch`): the binary and an empty `data/` dir owned by
  uid 65534 — no libc, shell or anything else. Runs as non-root.
- **`Dockerfile.optimised.dockerignore`** sends only `server.c` as build context.
- **Parity test:** `./app/test/api.sh <image>` runs the same black-box checks
  against any image, e.g. `docker-workshop:starter` and `docker-workshop:optimised`.

| | Starter | Optimised |
|---|---|---|
| Image size | 1.68GB | 199kB (56kB compressed) |
| Clean build | 4.6s (31.7s with base image pull) | 2.3s |
| Rebuild after code change | 4.4s | 1.1s |
| Startup | 0.38s | 0.18s |

Known differences from Express: gzip/deflate request bodies and non-UTF-8
charsets return 500, and unknown routes return a JSON 404.
