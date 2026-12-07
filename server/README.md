# daylight_server

The core's two tools over HTTP for several users at once: `daylight` (sun and sky) and `views` (what each element
sees), chosen per job (`tool`). The core (`../kit-sim_daylight`, a git submodule) is linked in-process and traces on
OptiX or, where OptiX is not to be had, in plain CUDA (`DAYLIGHT_BACKEND`, [Flags](#flags)); the server runs on the
GPU box, and browsers and scripts on the LAN talk to it. Both ways to start it, step by step: the repository's
[README](../README.md#start).

```
cmake --preset vs2022 && cmake --build --preset release && ctest --preset release   # build/RelWithDebInfo/daylight_server.exe
build\RelWithDebInfo\daylight_server.exe --web ..\web\dist                           # also serves the built frontend on :8080
```

The frontend's 3D view (the USD viewer) runs a threaded wasm core, so `--web` serves its files cross-origin isolated
(`Cross-Origin-Opener-Policy: same-origin`, `Cross-Origin-Embedder-Policy: require-corp`; the API and the docs pages
are unchanged). Browsers honour isolation only in a secure context: `http://localhost` works, LAN browsers need HTTPS
in front of the server (a TLS reverse proxy) or a port forward to their own localhost.

On Linux: `cmake --preset linux && cmake --build --preset linux-release` (gcc 13, CUDA 12.x, Ninja; the OptiX headers
are optional there, see the core's README), or one of the two container images under [Containers](#containers).

## API documentation (served by the server)

| URL | What |
|---|---|
| `/docs` | Swagger UI: every endpoint with parameters, schemas, examples and try-it-out |
| `/redoc` | ReDoc: the same as a reference page |
| `/openapi.json` | OpenAPI 3.1, the machine-readable source; agents should read this |
| `/llms.txt` | a short plain-text guide for agents (workflow, units, limits) pointing at `/openapi.json` |
| `/usage/daylight`, `/usage/views` | each tool's CLI usage text: every flag a job's `args` take, with defaults |

The routes by tag, as operation ids:

- **meshes:** `uploadMesh`, `meshExists`, `meshesMissing`
- **jobs:** `submitJob`, `listMyJobs`, `getJob`, `cancelJob`, `getJobValues`; **run:** `runSync`
- **weather:** `proxyDownload`
- **sets:** `listSets`, `saveSet`, `deleteSet`
- **meta:** `getHealth`, `getUsage`, `getOpenApi`, `getLlmsTxt`, `getDocs`, `getRedoc`
- **agents** (`--mcp`): `mcpMessage`, `mcpGet`, `bridgeNext`, `bridgeResult`, `readLocalPath`, `listReports`,
  `saveReport`, `deleteReport`, `printReport`, `getReportPdf`, `getSession`, `putSession`, `deleteSession`

The description lives in [openapi.json](openapi.json), the guide in [llms.txt](llms.txt) and the MCP tools in
[mcp.json](mcp.json); all three are embedded into the exe at build time. `ctest` runs [check_openapi.mjs](check_openapi.mjs),
which fails when a route in `src/server.cpp` is missing from the description (or the reverse), an operation lacks an
id, summary, description or documented responses, `llms.txt` does not name an operation id, or a tool in `mcp.json`
is not named in the `mcpMessage` description. `npx @redocly/cli lint openapi.json` (config [redocly.yaml](redocly.yaml))
validates it against the spec. Change an endpoint: edit `server.cpp` and `openapi.json` together.

## Several users

- **One GPU, one job at a time.** `POST /jobs` validates the request at once and queues it; one worker thread runs the
  queue in order. Uploads, validation, cached answers, status polls and weather downloads run on the HTTP thread pool
  and never wait for the GPU (measured: about 1 ms each while a 1M-face annual job runs).
- **Progress and cancel.** `GET /jobs/{id}?wait=25` long-polls the state and the queue position; `DELETE /jobs/{id}`
  removes a queued job at once and stops a running one at its next trace chunk. `POST /run` is the blocking variant.
- **Fairness.** Each client (header `X-Client-Id`, else the network address) may have `--client-jobs` jobs (default 2)
  queued or running (`429` beyond that); the queue holds `--max-queue` jobs (default 32, then `503`). `GET /jobs` lists
  only the caller's own jobs.
- **Isolation without accounts.** No authentication; jobs are addressed by random UUIDs that only their owner knows,
  meshes by ids their clients choose: the daylight-mesh client's derive from the bytes' SHA-256 (with the mesh's name
  folded in when it has one), so only a client holding the same geometry can name one (and the server never sends
  mesh bytes back). One name per id: the last PUT's. No CORS headers, so other web pages cannot drive the server.

## Caching

- Meshes: uploaded once, kept in RAM by id (LRU, `--mesh-cache-mb`). A job naming an unknown id gets `404 {missing}`;
  the client uploads those and resubmits (`runRemote` in `bindings/ts` does this).
- Identical request (same mesh ids, args, weather): answered from the result cache at once (`cache.response: hit`).
- Scenes: the acceleration structures of the last `--gpu-scenes` (default 4) scenes stay on the GPU, so users who
  alternate between models do not rebuild each other's (`cache.scene: reused`; what makes a scene: `CacheReport` in
  `/docs`). New `--optics` values reuse a scene while the layout of its transmitting and reflecting slots stays. The
  report is the core's own (`Result::sceneReused`).
- Weather: every `/proxy` download stays on disk under `--cache` (delete the file to refresh); parsed EPWs stay in RAM.

## Simulation flags

A job's `args` go to the core's CLI parser unchanged (`daylight` or, with `tool=views`, `views`; every flag in
`/usage/{tool}`, the same text as the CLI's `-h`), so the server stays agnostic of materials: `.dmesh` uploads may carry a uint16 optics slot per face (header flags bit 0), `--optics` gives meshes and
slots their numbers by mesh name (`PUT /mesh/{id}?name=`, else the id), `--transmission on` and `--fresnel off` switch
the glass and porous paths, and `--bounces N` (0..20, default 0) adds the light the model reflects (up to N diffuse
reflections by each slot's RHO) to diffuse, radiation, irradiance and illuminance, never to direct or sun hours.
Ladybug mode refuses `--transmission on` and `--bounces` above 0. `--bounce-samples M` (64..65536, default 1024) sets
the paths per sensor: the reflected-light pass takes about 2 s per million sensors at 1024 on a city-like model (RTX
2060; linear in M, more among dense overlapping geometry and indoors), and its noise falls as 1 / sqrt(M) (annual
values average it out; raise M to 4096-16384 for a single `--time` instant). Rows or switches out of range are a
`400`; rows the run's meshes do not resolve (unknown or ambiguous name, slot out of range, a row given twice) fail the
job (500).

A run the machine has no memory for (host RAM, or GPU memory for the scene) fails its job with `507` and the server
keeps running; a result over 134,217,728 values (rows x columns) is refused with `413` before it is queued.

## Flags

`--port 8080`, `--web DIR` (static files), `--cache DIR` (default `%LOCALAPPDATA%\daylight_server`; on Linux
`$XDG_CACHE_HOME/daylight_server`, else `~/.cache/daylight_server`), `--max-mb 2048`
(request body limit), `--mesh-cache-mb 2048`, `--client-jobs 2`, `--max-queue 32`, `--job-ttl-min 15` (how long finished
jobs stay readable), `--results-mb 1024` (finished jobs' results kept at most; the oldest go first), `--gpu-scenes 4`, `--mcp` (the agent routes, below), `--browser PATH` (Chrome or Edge for report
PDFs and the hidden instance; default the one registered under Windows App Paths; on Linux `DAYLIGHT_BROWSER`, else
the first Chrome or Chromium on the `PATH`), `--app-url URL` (the app the hidden instance opens; default this server's
`--web` app), `--files-root DIR` (the app's `open_model` reads files under DIR only; default: any path).

Environment: `DAYLIGHT_BACKEND=auto|optix|cuda` picks the core's ray tracing backend (`auto`: OptiX when it starts, else
the CUDA one; `/health` and every job's manifest name the one in use as `backend`), `DAYLIGHT_MCP_TOKEN` lets agents on
other machines in ([Containers](#containers)), `DAYLIGHT_BROWSER_NO_SANDBOX=1` starts Chrome without its sandbox on
Linux (containers).

Weather downloads use the Windows-bundled `curl.exe` (on Linux: `curl` on the `PATH`) and only these URL prefixes (see `proxyDownload` in `/docs`):
the EnergyPlus station index on raw.githubusercontent.com, EnergyPlus weather files on S3 (see the EnergyPlus weather
data licence), and PVGIS (European Commission JRC; 30 requests per second per IP).

## Analysis sets

The web app saves its analysis sets (one analysis' roles by prim path per model, its settings and the shown result) and
its combined views (weighted combinations of sets' results) here, one JSON object each in `<cache>\sets\<id>.json`
(their fields: `AnalysisSet` and `CombinedView` in `/docs`):
`GET /sets` lists them, `PUT /sets/{id}` stores one (at most 256 KB, one JSON object, written to a temporary file and
renamed; at most 500 sets, a new one past that is `409`), `DELETE /sets/{id}` removes one. These routes need no
`--mcp` and answer every client: every browser that reaches the server sees and edits the same sets, with no owner and
no version check (the last write wins), and the agent reaches them through the app's tools.

## Agents (MCP)

`--mcp` lets agents on this machine work with the web app over MCP: Claude Code or Claude Desktop opens models (A to
D, USD variants included), sets roles, settings and cameras, runs the Daylight and the View analysis, reads results,
saves, opens and runs analysis sets and weighs them into combined views (the Combined tab), takes screenshots of any
shape, sections the views with clipping planes and boxes (view only: runs use the whole model), edits the Results
charts, writes PDF reports in the kit-ui `kit-report` layout (one option, or 2 to 4 compared) and talks through what
the results mean. The app has no chat: the
agent drives the open app tab and everything it changes shows there. `POST /mcp` answers the handshake and the tool
list from [mcp.json](mcp.json) and relays each tool call to the tab (`web/src/mcp`); `/docs` documents the routes (tag
`agents`) and lists the tools under `mcpMessage`.

```
build\RelWithDebInfo\daylight_server.exe --web ..\web\dist --mcp
```

- **Claude Code:** `claude mcp add --transport http daylight http://127.0.0.1:8080/mcp`, then `/mcp` lists the tools. If
  it does not connect, start Claude Code with `MCP_PROTOCOL_NEGOTIATION=legacy` (the server speaks the MCP revisions
  2025-11-25, 2025-06-18 and 2025-03-26, which have the `initialize` handshake).
- **Claude Desktop** runs local servers only as stdio commands (its connectors run in Anthropic's cloud and cannot reach
  this machine), so [mcp-stdio.mjs](mcp-stdio.mjs) (Node 18 or later, no packages) relays its messages to `POST /mcp`.
  Merge the entry into `%APPDATA%\Claude\claude_desktop_config.json` with absolute paths (`where node` shows node.exe;
  Claude Desktop does not quote `args`, so keep the script path free of spaces), restart Claude Desktop and read
  `%APPDATA%\Claude\logs\mcp*.log` if the tools do not show. A URL after the script path picks another server.

  ```json
  { "mcpServers": { "daylight": { "command": "C:\\Program Files\\nodejs\\node.exe",
                                  "args": ["F:\\Github\\kit-sim_daylight_frontend\\server\\mcp-stdio.mjs"] } } }
  ```

- **Every call answers within 55 s** (Claude Desktop ends tool calls at about 60 s): a run, a big model or a PDF goes on
  in the app, the reply says `running` or `generating`, and the agent calls again.
- **Keep the app tab open.** Background and minimised tabs work, but a browser that discards tabs to save memory loses
  the loaded models: put the app's address on its list of sites to always keep active (Chrome: Settings > Performance;
  Edge: Settings > System and performance, "Never put these sites to sleep"). **One tab per address:** each tab holds
  one long poll open and browsers allow 6 connections per host, so several tabs slow each other's model downloads;
  calls go to the tab focused last.
- **Claude-only mode.** With no app tab open, the first tool call starts the app hidden in headless Chrome (or Edge) and
  the agent works there. It needs `--web` (or `--app-url URL` for an app served elsewhere, such as the Vite dev server
  on `http://localhost:5173/`) and a browser (`--browser PATH`, else the one registered under Windows App Paths). The
  hidden instance has its own profile in `<cache>\agent-profile` and takes about 1.5 GB of memory with a model loaded.
  It ends with the server, or when you open the app: the app picks its session up (models, roles, settings, camera,
  results) and the server closes it. A tool call that finds no tab first gives one 5 s to come back (a page reloading,
  or an app tab reconnecting after a server restart: it retries every 3 s), so the hidden instance never starts beside
  the app you have open; should it start anyway (a frozen background tab), the app's next poll closes it when it has
  changed nothing, else reloading the app picks its session up. A hidden page that cannot reach the server (a wrong
  `--app-url`, a host name other than localhost or 127.0.0.1, a dev server that does not forward `/bridge`) makes tool
  calls say so after 30 s; one that stops polling for a minute is started again.
- **Reports** live in `<cache>\reports\<id>\`: `report.json` (the spec the agent saved, which you edit in the app: charts
  with the settings button in Results, cameras in the Views menu), `index.html` (the page last printed) and `report.pdf`,
  printed by the same browser in headless mode (profile `<cache>\pdf-profile`). After editing, generate the PDF again from
  the Reports menu; a PDF viewer that locks `report.pdf` stops that (`409`), so close the PDF first.
- **This machine only, unless the server has a token.** Without `--mcp` the agent routes (`/mcp`, `/bridge`, `/files`, `/reports`, `/session`) answer
  `404`. With it they answer only requests from this machine (TCP peer 127.0.0.1 or ::1, `Host` localhost, 127.0.0.1 or
  [::1], same origin, no proxy headers: `Forwarded`, `X-Forwarded-*`, `X-Real-IP`, `Via`; else `403`), since they read
  files on this machine and drive its browser; LAN users keep the app and the job API. Two setups make a LAN user look
  local, so do not combine them with `--mcp`: an SSH port forward (`ssh -L 8080:localhost:8080`), and a reverse proxy on
  this machine that adds none of those headers (nginx: `proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;`
  makes the agent routes refuse its requests). The app's own dev server (`vite --host`, `vite preview --host`) names a
  client from another machine in `X-Forwarded-For` (web/vite.config.ts), so the agent routes refuse it too.
  With `DAYLIGHT_MCP_TOKEN` set in the server's environment, `POST /mcp` and `GET /reports*` also answer any request
  that carries `Authorization: Bearer <token>`; `/bridge`, `/files` and `/session` stay this machine's
  ([Containers](#containers)).
- **Smoke test:** `node test\mcp-smoke.mjs --web ..\web\dist` starts servers of its own (ports 18100 and 18101, a fresh
  cache) and checks the agent routes end to end in Claude-only mode: `404` without `--mcp`, the gate, the handshake, the
  fixture [test/building.usda](test/building.usda) through the tools to two PDF reports, and `mcp-stdio.mjs`.
- **Linux smoke test:** `bash test/linux-smoke.sh build/RelWithDebInfo/daylight_server` needs no GPU and no browser: the
  token gate from a second address of the machine, `--files-root`, and the browser layer against a fake browser (the
  hidden instance in its watched process group, ended with the server even on `kill -9`; a stale profile lock; the
  browser's messages in `<cache>/agent-profile.log`; the PDF print; `SIGTERM`).
- **Large-model bench:** `node test\bench.mjs --selftest`; `--mode server` (the client lib on a server of its own) and
  `--mode browser` (Chrome or Playwright's Firefox through these tools) time the core's `validate/big.py` models and cases
  into `<root>\results.jsonl`; usage at the top of [test/bench.mjs](test/bench.mjs).

## Containers

[../Containerfile](../Containerfile) builds the server for Linux as one of two images (Podman shown; Docker was not
tried: it would need `-f Containerfile` on `build`, a `.dockerignore` like `.containerignore`, and `--gpus all` in
place of `--device nvidia.com/gpu=all`):

| target | holds | build |
|---|---|---|
| `api` | the server alone: the job API with `/docs`, `/redoc`, `/openapi.json` and `/llms.txt`; `/` redirects to `/docs` | `podman build --target api -t kit-sim-api .` |
| `app` | the same plus the web app at `/`, and Chrome for Testing for the agent routes: `--mcp` is on, so agents get screenshots and PDF reports with no browser window anywhere | `cd web && npm run core && npm run build && cd ..`, then `podman build --target app -t kit-sim-app .` |

```
podman run --rm --device nvidia.com/gpu=all -p 8080:8080 -v kit-sim-data:/data kit-sim-api
podman run --rm --init --device nvidia.com/gpu=all -p 8080:8080 -v kit-sim-data:/data -v ./models:/data/models:ro -e DAYLIGHT_MCP_TOKEN=<a long random string> kit-sim-app
```

- **GPU.** The images run on the core's CUDA ray tracing backend wherever CUDA reaches the container: Podman or Docker
  on WSL2 (where NVIDIA's driver has no OptiX), and Linux hosts with a compute-only driver. OptiX is compiled in as well
  (`--build-arg OPTIX=OFF` leaves it out) and is picked by itself where the host's full driver brings `libnvoptix.so.1`
  and `libnvidia-rtcore.so` into the container (Docker: `-e NVIDIA_DRIVER_CAPABILITIES=compute,utility,graphics`;
  Podman: a CDI spec that lists them). `GET /health` says which one runs (`"backend": "optix"` or
  `"cuda (OptiX: <why not>)"`, `pending` before the first job); `-e DAYLIGHT_BACKEND=cuda` or `optix` forces one. The
  host needs the NVIDIA Container Toolkit (Podman: `nvidia-ctk cdi generate --output=/etc/cdi/nvidia.yaml`, again after
  every driver update; toolkit 1.20 in a Podman machine wrote the spec by itself, `nvidia-ctk cdi list` shows it).
- **From the Windows host** a container under Podman answers on `http://127.0.0.1:8080`, not on `localhost` (which
  gets an empty answer).
- **Data.** `/data` (a volume) holds the cache: weather files, analysis sets, reports and the browser profiles. The
  `app` image starts with `--files-root /data`, so `open_model` reads models mounted under `/data` and nothing else.
  Keep `/data` a named volume (Chrome's profiles need a Linux file system) and mount model folders below it. The
  hidden Chrome's own messages are in `/data/agent-profile.log`, a print's in `/data/pdf-profile.log`: the place to
  look when a tool call says the hidden instance did not poll (`podman exec <container> cat /data/agent-profile.log`).
- **`app`: the web build comes from the host.** `web/dist` is copied in as it is, because building it needs the viewer
  submodule's core and the kit-ui package, which the host has. Without `web/dist` the `app` target stops at its `COPY`;
  `api` needs neither Node nor the submodule `USD_WebViewer`.
- **Agents from other machines.** In a container nobody is "this machine", so the `app` image is made for the token:
  with `DAYLIGHT_MCP_TOKEN` set (pass it at run time, never bake it into an image), `POST /mcp` and `GET /reports*`
  answer requests with `Authorization: Bearer <token>`. Their tool calls go to the app the server runs in its hidden
  Chrome (the only tab a container can have; on a desktop with the token set they go, like a local agent's, to the
  app tab open on that machine first). Claude Code:
  `claude mcp add --transport http daylight https://HOST/mcp --header "Authorization: Bearer <token>"`. A report's
  `url` in a tool answer names the server as the hidden app sees it (`http://127.0.0.1:8080/reports/<id>/pdf`): fetch
  that path from the host you called, with the token. Put a TLS reverse proxy in front for any network that is not
  yours: the token and the models travel in the clear otherwise.
- **One app per server.** All agents of one server share its one hidden app (models A to D, roles, results): run a
  container per user or team. A browser tab on `http://HOST:8080/` is its own app as on any LAN; the agent routes do not
  reach it.
- **Rendering.** Without a GPU graphics driver in the container (WSL2, compute-only drivers) the hidden Chrome draws the
  3D view in software (SwiftShader). That is fine for report figures of ordinary models; a screenshot of a very large
  one may take longer than a tool call's 55 s.
- **Chrome runs without its sandbox** in the `app` image (`DAYLIGHT_BROWSER_NO_SANDBOX=1`): the sandbox needs user
  namespaces, which a container's default seccomp profile blocks. It opens this server's own app and its report pages
  only.
- **`--init`** on the `app` image's `run` puts a small init process in front of the server, which reaps the helper
  processes Chrome leaves behind when it ends (without it each stays as a zombie until the container stops).
- **Licences.** The base images are NVIDIA's (NVIDIA Deep Learning Container License), the OptiX headers used at build
  time come from [NVIDIA/optix-dev](https://github.com/NVIDIA/optix-dev) under NVIDIA's SDK licence (it asks for
  notice before commercial use): check both before offering a hosted service to third parties.
