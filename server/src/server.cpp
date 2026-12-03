// SPDX-License-Identifier: Apache-2.0 AND LicenseRef-Commons-Clause-1.0
// daylight_server: the daylight and views CLIs over HTTP for several users at once, core linked in-process (OptiX needs
// the GPU box, so no WASM). One worker thread owns the GPU and runs queued jobs one after another; everything else (uploads,
// validation, cached answers, status polls, weather downloads) runs on the HTTP thread pool and never waits for it.
// The API is self-describing: GET /openapi.json (OpenAPI 3.1, embedded from server/openapi.json), /docs (Swagger UI),
// /redoc (ReDoc) and /llms.txt (a plain-text guide for agents). With --mcp, agents on this machine drive the web app
// over MCP (POST /mcp): each tool call is relayed to the app's browser tab, or to a hidden instance the server starts;
// the app keeps its reports here and has a headless browser print them to PDF.
//
// Sections, in order (search for "---- <name>"):
//   state       MeshEntry, Res, Job, Call, Tab, Server: what the process keeps, and which mutex guards it
//   helpers     ids, hashes, JSON strings, mesh names, the download allowlist, files, responses
//   jobs        queue positions, status JSON, request parsing (Refusal), the response cache, the GPU worker
//   agents      --mcp: the tool relay to app tabs, the hidden instance, reports printed to PDF
//   docs pages  the embedded Swagger UI and ReDoc pages
//   main        flags, then the routes by openapi.json tag: meta, meshes, weather, jobs, run, sets, agents
#include "cli.h"
#include "daylight.h"
#include <httplib.h>
#include <cuda_runtime.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "agent.h"
#include "llms_txt.h"
#include "mcp_json.h"
#include "openapi_json.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
using namespace daylight;
using Clock = std::chrono::steady_clock;

namespace {

// A process this server started (the browser): its handle on Windows; elsewhere the pid of its watcher, which is also
// the id of the process group both are in. Proc{} is none.
#ifdef _WIN32
using Proc = HANDLE;
#else
using Proc = pid_t;
#endif

// ---------------------------------------------------------------------------------------------------- state
// An uploaded mesh in the LRU (PUT /mesh/{id}): the parsed mesh, its share of meshCap, and the tick of its last use.
struct MeshEntry { std::shared_ptr<const SimulationMesh> mesh; size_t bytes = 0; uint64_t used = 0; };

// A finished run's answer, kept once and shared by its job, later identical requests (the response cache) and every
// GET: the manifest's fields as JSON text (columns, duration_h, dirs, meshes, run_s, total_s, rows, cols; the opening
// brace, no closing one) and the values as float32, column-major [cols][rows] (GET /jobs/{id}/values sends them as is).
struct Res {
  std::string manifest;
  std::vector<float> values;
  size_t rows = 0, cols = 0;
  std::string scene, weather;     // the cache report: scene built | reused, weather hit | miss | none
  size_t bytes() const { return manifest.capacity() + values.capacity() * sizeof(float); }
};
constexpr size_t kInlineValues = size_t(4) << 20;   // values a JSON answer carries inline (values_b64) at most

enum class State { Queued, Running, Done, Error, Cancelled };
// The state as the API spells it (JobStatus.state).
const char* name(State s) { static const char* n[] = {"queued", "running", "done", "error", "cancelled"}; return n[int(s)]; }
// No more changes come: done, error or cancelled.
bool finished(State s) { return s == State::Done || s == State::Error || s == State::Cancelled; }

struct Job {
  std::string id, client, key;                    // key: the request identity for the response cache
  // inputs, immutable once queued
  bool views = false;                             // the tool: views (its args in vargs, no weather), else daylight (args)
  cli::Args args;
  views::cli::Args vargs;
  Weather weather;
  bool haveWeather = false;
  std::string weatherCache;                       // hit | miss | none (the cache report)
  std::vector<std::pair<std::shared_ptr<const SimulationMesh>, bool>> meshes;   // mesh, sensor
  std::string sceneKey;
  std::atomic<bool> cancel{false};
  std::atomic<double> progress{0};                // running: the share of sensors traced, set by the core per chunk
  // outputs and state, guarded by Server::jobsMu
  State state = State::Queued;
  std::time_t created = 0, started = 0, ended = 0;
  std::shared_ptr<const Res> res;                 // done: the result
  bool hit = false;                               // answered from the response cache
  std::string error;                              // error / cancelled: the message
  int status = 0;                                 // error: the HTTP status POST /run answers
  size_t rows = 0, cols = 0;                      // the result's size, known at submission
};

// Agent routes (--mcp), guarded by Server::mcpMu: a tools/call relayed to an app tab (POST /mcp -> GET /bridge/next ->
// POST /bridge/result/{id}), and the tabs that poll for them (one per page load, X-Client-Id).
struct Call { std::string id, params, result; bool done = false; };   // params: the raw tools/call params
// One page load of the app polling GET /bridge/next: its pending calls, and what picks the tab a call goes to.
struct Tab {
  std::deque<std::shared_ptr<Call>> queue;        // not yet handed out
  Clock::time_point seen, focus;                  // last poll; last poll that said the window has focus (server clock)
  int parked = 0;                                 // polls open now (a tab with one is never purged)
  bool headless = false;                          // the hidden instance (kind=headless): any tab of the user's goes first
};

struct Server {
  std::mutex meshMu;                              // mesh LRU
  std::unordered_map<std::string, MeshEntry> meshes;
  size_t meshBytes = 0, meshCap = size_t(2048) << 20;
  uint64_t tick = 0;

  std::mutex cacheMu;                             // parsed weather + identical-request responses
  std::unordered_map<std::string, std::shared_ptr<const Weather>> weather;
  std::list<std::pair<std::string, std::shared_ptr<const Res>>> responses;   // most recent first
  size_t responseBytes = 0, responseCap = size_t(256) << 20;

  std::mutex jobsMu;                              // job table, queue, running job; jobsCv signals every change
  std::condition_variable jobsCv;
  std::unordered_map<std::string, std::shared_ptr<Job>> jobs;
  std::deque<std::shared_ptr<Job>> queue;
  std::shared_ptr<Job> running;
  int clientJobs = 2, maxQueue = 32, ttlMin = 15, gpuScenes = 4;
  size_t resultCap = size_t(1024) << 20;          // finished jobs' results kept at most (oldest go first)

  std::mutex dl;                                  // one download at a time (the .part -> file rename)
  fs::path dir;                                   // disk cache of /proxy
  std::string gpu;                                // device name for /health

  std::mutex mcpMu;                               // agent routes: tabs, calls, session, hidden instance; mcpCv signals every change
  std::condition_variable mcpCv;
  std::unordered_map<std::string, Tab> tabs;      // by X-Client-Id
  std::unordered_map<std::string, std::shared_ptr<Call>> calls;   // relayed, not yet answered
  std::string session;                            // PUT /session: the hidden instance's record for the app to pick up (raw JSON)
  Proc hidden{};                                  // the hidden instance's browser process
#ifdef _WIN32
  HANDLE job = nullptr;                           // the job object that ends it and its children
#endif
  Clock::time_point hiddenSeen;                   // its start, then its last poll (kind=headless): a minute without one restarts it
  fs::path browser;                               // --browser, else the one find_browser() finds ("" = none)
  std::string appUrl;                             // what the hidden instance opens: --app-url, else this server's --web app
  fs::path filesRoot;                             // --files-root (canonical): GET /files serves nothing outside it ("" = any path)
  std::string token;                              // DAYLIGHT_MCP_TOKEN: remote agents with it may use /mcp and read /reports
  std::string backend = "pending";                // the core's ray tracing backend, known after the first job (jobsMu)

  std::mutex repMu;                               // reports: spec writes, the list, deletes
  std::mutex setMu;                               // analysis sets: writes, the list, deletes
  std::mutex pdfMu;                               // one PDF print at a time (one browser profile)
};

// ---------------------------------------------------------------------------------------------------- helpers
// 64-bit FNV-1a: cache keys and file names, not security (ids that must be unguessable come from uuid()).
uint64_t fnv1a(const std::string& s) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
  return h;
}
// v as 16 lower-case hex digits.
std::string hex(uint64_t v) { char b[17]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }

std::string uuid() {   // random v4 UUID: job ids are unguessable, so users cannot read or cancel each other's jobs
  static std::mutex mu;
  static std::mt19937_64 rng{std::random_device{}() ^ (uint64_t(std::random_device{}()) << 32)};
  uint64_t a, b;
  { std::lock_guard<std::mutex> lock(mu); a = rng(); b = rng(); }
  a = (a & ~0xF000ull) | 0x4000ull;                         // version 4
  b = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;  // variant 10
  char s[37];
  std::snprintf(s, sizeof s, "%08llx-%04llx-%04llx-%04llx-%012llx", (unsigned long long)(a >> 32), (unsigned long long)((a >> 16) & 0xFFFF),
                (unsigned long long)(a & 0xFFFF), (unsigned long long)(b >> 48), (unsigned long long)(b & 0xFFFFFFFFFFFFull));
  return s;
}

// t as a quoted JSON ISO 8601 UTC string ("2026-01-02T03:04:05Z"), or the JSON literal null for 0 (not yet).
std::string iso(std::time_t t) {
  if (!t) return "null";
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char b[32];
  std::strftime(b, sizeof b, "\"%Y-%m-%dT%H:%M:%SZ\"", &tm);
  return b;
}

std::string json_str(const std::string& s) {   // JSON string literal
  std::string o = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += char(c);
  }
  return o + "\"";
}

// Mesh names as the TS binding makes them: [A-Za-z0-9._-], else "_"; empty -> "mesh". Uniqueness per run is in the worker.
std::string sanitise(const std::string& n) {
  std::string s;
  for (char c : n) s += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') ? c : '_';
  return s.empty() ? std::string("mesh") : s;
}
// A mesh id as the routes take it: 1 to 64 of [A-Za-z0-9-] (a SHA-256 hex, or a client's own id).
bool valid_id(const std::string& id) {
  if (id.empty() || id.size() > 64) return false;
  for (char c : id) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-')) return false;
  return true;
}

// The only URLs this process ever fetches: literal prefixes (SSRF guard).
const char* const kAllow[] = {
    "https://raw.githubusercontent.com/NREL/EnergyPlus/develop/weather/master.geojson",
    "https://energyplus-weather.s3.amazonaws.com/",
    "https://re.jrc.ec.europa.eu/api/v5_3/tmy?",
};
bool allowed(const std::string& url) {
  for (const char* p : kAllow) if (url.rfind(p, 0) == 0) return true;
  return false;
}

// url -> cached file in S.dir (named by the URL hash); downloads on a miss. curl.exe ships with Windows 10 1803+; the
// container images install curl.
// ponytail: curl through argv (no shell; the URL passed the allowlist); WinHTTP or httplib+OpenSSL if a host lacks curl
bool fetch_cached(Server& S, const std::string& url, fs::path& out, bool& hit, std::string& err) {
  std::lock_guard<std::mutex> lock(S.dl);
  out = S.dir / (hex(fnv1a(url)) + ".bin");
  hit = fs::exists(out);
  if (hit) return true;
  const std::string tmp = out.string() + ".part";
#ifdef _WIN32
  const intptr_t rc = _spawnlp(_P_WAIT, "curl.exe", "curl.exe", "-fsSL", "--max-time", "120", "-o", tmp.c_str(), url.c_str(), nullptr);
#else
  const char* const argv[] = {"curl", "-fsSL", "--max-time", "120", "-o", tmp.c_str(), url.c_str(), nullptr};
  pid_t pid = 0;
  int st = 0, rc = 127;   // 127: no curl on the PATH
  if (posix_spawnp(&pid, "curl", nullptr, nullptr, const_cast<char* const*>(argv), environ) == 0 && waitpid(pid, &st, 0) == pid)
    rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
#endif
  std::error_code ec;
  if (rc != 0) { fs::remove(tmp, ec); err = "download failed (curl exit " + std::to_string(rc) + "): " + url; return false; }
  fs::rename(tmp, out, ec);
  if (ec) { err = "cannot store " + out.string(); return false; }
  return true;
}

// The whole file as bytes; "" when it cannot be opened (callers check existence first where that matters).
std::string read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// Writes body as the whole file (created or truncated); false when the write failed.
bool write_file(const fs::path& p, const std::string& body) {
  std::ofstream f(p, std::ios::binary);
  f << body;
  f.close();
  return !f.fail();
}

// Memory still to be had for a message: free physical RAM and free commit (RAM + page file; elsewhere: swap), in GB.
std::string memory_now() {
  char b[96];
#ifdef _WIN32
  MEMORYSTATUSEX m{sizeof m};
  if (!GlobalMemoryStatusEx(&m)) return "unknown memory free";
  std::snprintf(b, sizeof b, "%.1f GB RAM free, %.1f GB commit free", m.ullAvailPhys / 1073741824.0, m.ullAvailPageFile / 1073741824.0);
#else
  struct sysinfo m{};
  if (sysinfo(&m) != 0) return "unknown memory free";
  std::snprintf(b, sizeof b, "%.1f GB RAM free, %.1f GB swap free", double(m.freeram) * m.mem_unit / 1073741824.0,
                double(m.freeswap) * m.mem_unit / 1073741824.0);
#endif
  return b;
}
// An error the core or the driver reports as running out of memory (CUDA "out of memory", OptiX *_OUT_OF_MEMORY).
bool out_of_memory(std::string e) {
  for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return e.find("out of memory") != std::string::npos || e.find("out_of_memory") != std::string::npos;
}

// Answers with status and a plain-text body: every error (ErrorText in openapi.json) and the usage texts.
void text(httplib::Response& res, int status, const std::string& body) { res.status = status; res.set_content(body, "text/plain; charset=utf-8"); }
// Answers with status and a body that is already JSON text.
void json(httplib::Response& res, int status, const std::string& body) { res.status = status; res.set_content(body, "application/json"); }

// Who a request is for the per-client job limit: its X-Client-Id (first 64 bytes), else its remote address.
std::string client_of(const httplib::Request& req) {
  const std::string h = req.get_header_value("X-Client-Id");
  return h.empty() ? "addr:" + req.remote_addr : "id:" + h.substr(0, 64);
}

// ---------------------------------------------------------------------------------------------------- jobs
// Jobs ahead of j (the running one included); 0 for the running job. Caller holds jobsMu.
int position(const Server& S, const Job& j) {
  if (j.state == State::Running) return 0;
  if (j.state != State::Queued) return 0;
  int i = S.running ? 1 : 0;
  for (const auto& q : S.queue) { if (q.get() == &j) return i; ++i; }
  return i;
}

// The values row-major as float64 (the float32 values widened), base64: the inline form JSON clients read.
std::string values_b64(const Res& r) {
  std::string raw(r.rows * r.cols * sizeof(double), '\0');
  double* out = reinterpret_cast<double*>(raw.data());
  for (size_t e = 0; e < r.rows; ++e)
    for (size_t c = 0; c < r.cols; ++c) out[e * r.cols + c] = r.values[c * r.rows + e];
  return httplib::detail::base64_encode(raw);
}

// A finished job's result fields: the manifest, the cache report, where the values are, and (inline) the values.
std::string result_fields(const Job& j, bool inline_) {
  const Res& r = *j.res;
  std::string v = r.manifest.substr(r.manifest.find('{') + 1);
  v += ",\n  \"cache\": {\"response\": \"" + std::string(j.hit ? "hit" : "miss") + "\", \"scene\": \"" + r.scene + "\", \"weather\": \"" + r.weather + "\"}";
  v += ",\n  \"values\": {\"url\": \"/jobs/" + j.id + "/values\", \"dtype\": \"<f4\", \"order\": \"column-major\", \"shape\": [" +
       std::to_string(r.cols) + ", " + std::to_string(r.rows) + "], \"bytes\": " + std::to_string(r.values.size() * sizeof(float)) + "}";
  if (inline_ && r.rows * r.cols <= kInlineValues) v += ",\n  \"values_b64\": \"" + values_b64(r) + "\"";
  return v;
}

// The job as JSON; a finished job carries its result fields, the values themselves only with inline_ (?inline=1) and
// only up to kInlineValues: else GET /jobs/{id}/values. Caller holds jobsMu.
std::string view(const Server& S, const Job& j, bool inline_ = false) {
  std::string v = "{\"id\": " + json_str(j.id) + ", \"state\": \"" + name(j.state) + "\", \"position\": " + std::to_string(position(S, j)) +
                  ", \"created\": " + iso(j.created) + ", \"started\": " + iso(j.started) + ", \"finished\": " + iso(j.ended);
  if (j.state == State::Error || j.state == State::Cancelled) v += ", \"status\": " + std::to_string(j.status) + ", \"error\": " + json_str(j.error);
  if (j.state == State::Running) {   // how far the trace is, and the time left at that pace (once a chunk is done)
    const double p = j.progress.load(), elapsed = double(std::time(nullptr) - j.started);
    char b[96];
    std::snprintf(b, sizeof b, ", \"progress\": %.3f", p);
    v += b;
    if (p > 0) { std::snprintf(b, sizeof b, ", \"eta_s\": %.0f", elapsed * (1 - p) / p); v += b; }
  }
  if (j.state == State::Done && j.res) return v + "," + result_fields(j, inline_) + "\n}";
  return v + "}";
}

// Caller holds jobsMu: drop finished jobs past their time to live, then the oldest finished ones while their results
// together exceed resultCap (a dropped job answers 404, as an expired one does). A job finished less than a minute ago
// stays, so its client can still fetch the result.
void purge(Server& S) {
  const std::time_t now = std::time(nullptr);
  size_t kept = 0;
  for (auto it = S.jobs.begin(); it != S.jobs.end();)
    if (finished(it->second->state) && now - it->second->ended > S.ttlMin * 60) it = S.jobs.erase(it);
    else { kept += it->second->res ? it->second->res->bytes() : 0; ++it; }
  while (kept > S.resultCap) {   // ponytail: a scan per drop; jobs are a few hundred at most
    auto oldest = S.jobs.end();
    for (auto it = S.jobs.begin(); it != S.jobs.end(); ++it)
      if (finished(it->second->state) && it->second->res && now - it->second->ended >= 60 &&
          (oldest == S.jobs.end() || it->second->ended < oldest->second->ended)) oldest = it;
    if (oldest == S.jobs.end()) break;
    kept -= oldest->second->res->bytes();
    S.jobs.erase(oldest);
  }
}

struct Refusal { int status = 0; std::string body; std::string type = "text/plain; charset=utf-8"; };

// The result's size, known before the run: one row per sensor face (or point), `perSide` columns per side; refused (413)
// above what a browser can hold, before anything is queued. Then the scene's identity for the core's resident GAS.
// Without per-slot records (no --transmission, no --bounces) and without --no-occlude (the core keys its meshes by
// index), the GAS is the same whatever the meshes' order or roles: the sorted ids of the meshes that block rays (all of
// them with self-occlusion, else the context ones). Otherwise the ordered list, as the core numbers slots in mesh order.
// Hashed: a big model's ids are half a megabyte. views builds daylight's opaque scene (glass and targets are labels of
// its run), so the two tools share a scene under the same key.
bool sized(Job& j, const RunOptions& o, size_t perSide, int bounces, const std::vector<std::string>& sensors, const std::vector<std::string>& context,
           const char* fewer, Refusal& no) {
  for (const auto& [mesh, sensor] : j.meshes) if (sensor) j.rows += o.onVertices ? mesh->numPoints() : mesh->numFaces();
  j.cols = perSide * (o.sides == Sides::Both ? 2 : 1);
  if (constexpr size_t kMaxValues = size_t(1) << 27; j.rows * j.cols > kMaxValues) {
    no = {413, "error: " + std::to_string(j.rows) + " rows x " + std::to_string(j.cols) + " columns = " + std::to_string(j.rows * j.cols) +
                   " values, over the " + std::to_string(kMaxValues) + " one run can return; " + fewer + "\n"};
    return false;
  }
  const bool anyOrder = !o.transmission && bounces == 0 && o.noOcclude.empty();
  std::vector<std::string> ids;
  for (const auto& s : sensors) if (!anyOrder || o.selfOcclude) ids.push_back((anyOrder ? "" : "s:") + s);
  for (const auto& c : context) ids.push_back((anyOrder ? "" : "c:") + c);
  if (anyOrder) std::sort(ids.begin(), ids.end());
  std::string all;
  for (const auto& id : ids) all += id + "\n";
  j.sceneKey = hex(fnv1a(all)) + (anyOrder ? " sorted" : " ordered") + (o.selfOcclude ? " self" : " noself");
  return true;
}

// A views job's args (av: argv, "views" first): the views CLI's parser (which also checks the field), the HTTP-only
// rules, its size and scene. Target and --no-occlude names are checked by the run (a bad one fails the job, 500).
bool views_job(const std::shared_ptr<Job>& j, std::vector<char*>& av, const std::vector<std::string>& sensors,
               const std::vector<std::string>& context, Refusal& no) {
  auto fail = [&](int status, const std::string& msg) { no = {status, "error: " + msg + "\n"}; return false; };
  std::string err;
  if (views::cli::parse(static_cast<int>(av.size()), av.data(), j->vargs, err)) return fail(400, err + "\n" + views::cli::kUsage);
  views::cli::Args& a = j->vargs;
  if (a.help) { no = {200, views::cli::kUsage}; return false; }
  if (!a.sensors.empty() || !a.context.empty())
    return fail(400, "mesh files are not available over HTTP; PUT /mesh/{id} and name the ids in the sensors / context fields");
  if (!a.out.empty() || a.bench || !a.opt.dumpPath.empty()) return fail(400, "--out, --dump-rays and --bench are not available over HTTP");
  a.opt.verbose = false;
  j->weatherCache = "none";
  views::Field f;
  if (!views::field({}, a.opt, f, err)) return fail(400, err);
  // columns per side, in the core's order: sky ground obstruction obstruction_total, a share per group, glazing, the
  // isovist, the distances, each group's distances, reach_<D>
  std::unordered_set<std::string> groups;
  for (const auto& t : a.opt.targets) groups.insert(t.group);
  const size_t G = groups.size(), mean = (f.dist & views::DistMean) ? 1 : 0, minimum = (f.dist & views::DistMin) ? 1 : 0;
  const size_t perSide = 4 + G + (a.opt.transmission ? 1 : 0) + ((f.dist & views::DistIsovist) ? 1 : 0) + mean + minimum +
                         ((f.dist & views::DistGroup) ? G * (mean + minimum) : 0) + a.opt.reach.size();
  return sized(*j, a.opt, perSide, 0, sensors, context, "pick one side, fewer --reach distances or fewer receivers", no);
}

// Parses and validates one run request into a job (in the request thread), or explains why not. A request identical to
// an earlier one comes back as a finished job carrying the stored result (response cache).
std::shared_ptr<Job> make_job(Server& S, const httplib::Request& req, Refusal& no) {
  auto fail = [&](int status, const std::string& msg) { no = {status, "error: " + msg + "\n"}; return nullptr; };
  const std::vector<std::string> sensors = req.form.get_fields("sensors"), context = req.form.get_fields("context"), args = req.form.get_fields("args");
  const std::string epwUrl = req.form.get_field("epw_url"), tool = req.form.get_field("tool");
  const bool epwPart = req.form.has_file("epw"), viewsTool = tool == "views";
  if (!tool.empty() && tool != "daylight" && !viewsTool) return fail(400, "tool must be daylight (the default) or views");
  if (viewsTool && (epwPart || !epwUrl.empty())) return fail(400, "views takes no weather: drop the epw part and epw_url");
  if (sensors.empty()) return fail(400, "no sensor meshes: give one or more sensors fields with mesh ids (PUT /mesh/{id} first)");
  for (const auto& id : sensors) if (!valid_id(id)) return fail(400, "bad mesh id " + id.substr(0, 80));
  for (const auto& id : context) if (!valid_id(id)) return fail(400, "bad mesh id " + id.substr(0, 80));
  {
    const std::unordered_set<std::string> sensorIds(sensors.begin(), sensors.end());
    for (const auto& id : context) if (sensorIds.count(id)) return fail(400, "mesh " + id + " is both sensor and context");
  }
  if (epwPart && !epwUrl.empty()) return fail(400, "give epw or epw_url, not both");
  if (!epwUrl.empty() && !allowed(epwUrl)) return fail(400, "epw_url not in the allowlist (see GET /openapi.json, operation proxyDownload)");
  const std::string epwText = epwPart ? req.form.get_file("epw").content : std::string();
  const std::string weatherKey = epwPart ? "e:" + hex(fnv1a(epwText)) : epwUrl.empty() ? std::string() : "u:" + epwUrl;

  auto j = std::make_shared<Job>();
  j->id = uuid();
  j->client = client_of(req);
  j->created = std::time(nullptr);
  j->views = viewsTool;
  j->key = (viewsTool ? "t:views\n" : "") + weatherKey + "\n";   // a daylight request keys as before
  for (const auto& s : sensors) j->key += "s:" + s + "\n";
  for (const auto& s : context) j->key += "c:" + s + "\n";
  for (const auto& a : args) j->key += "a:" + a + "\n";

  { // identical request -> the stored result, shared (no copy), reported as a cache hit
    std::lock_guard<std::mutex> lock(S.cacheMu);
    for (auto it = S.responses.begin(); it != S.responses.end(); ++it)
      if (it->first == j->key) {
        S.responses.splice(S.responses.begin(), S.responses, it);
        j->res = it->second;
        j->hit = true;
        j->rows = j->res->rows;
        j->cols = j->res->cols;
        j->state = State::Done;
        j->started = j->ended = j->created;
        return j;
      }
  }

  { // meshes: unknown ids -> 404 {missing}; the job keeps shared pointers, so a later eviction does not affect it
    std::vector<std::string> missing;
    std::lock_guard<std::mutex> lock(S.meshMu);
    for (const auto* ids : {&sensors, &context})
      for (const auto& id : *ids) {
        auto it = S.meshes.find(id);
        if (it == S.meshes.end()) { missing.push_back(id); continue; }
        it->second.used = ++S.tick;
        j->meshes.emplace_back(it->second.mesh, ids == &sensors);
      }
    if (!missing.empty()) {
      std::string m = "{\"missing\": [";
      for (size_t i = 0; i < missing.size(); ++i) m += (i ? ", " : "") + json_str(missing[i]);
      no = {404, m + "]}", "application/json"};
      return nullptr;
    }
  }

  // the CLI's parser on the args, then the HTTP-only rules
  std::vector<std::string> argvS = {viewsTool ? "views" : "daylight"};
  argvS.insert(argvS.end(), args.begin(), args.end());
  std::vector<char*> av;
  for (auto& s : argvS) av.push_back(s.data());
  std::string err;
  if (viewsTool) return views_job(j, av, sensors, context, no) ? j : nullptr;
  if (cli::parse(static_cast<int>(av.size()), av.data(), j->args, err)) return fail(400, err + "\n" + cli::kUsage);
  cli::Args& a = j->args;
  if (a.help) { no = {200, cli::kUsage}; return nullptr; }
  if (!a.sensors.empty() || !a.context.empty())
    return fail(400, "mesh files are not available over HTTP; PUT /mesh/{id} and name the ids in the sensors / context fields");
  if (!a.epw.empty() || (a.clearSky && (epwPart || !epwUrl.empty())))
    return fail(400, "weather comes from the epw part, epw_url or --clear-sky, one of them");
  if (!a.out.empty() || a.bench || !a.opt.seriesPath.empty() || !a.opt.dumpBitsPath.empty() || !a.opt.dumpSky.empty() || !a.opt.dumpSun.empty())
    return fail(400, "--out, --timeseries, --dump-* and --bench are not available over HTTP");
  a.opt.verbose = false;

  // weather: the parsed-weather cache, else the upload or the proxy cache (parsing outside every lock)
  j->weatherCache = "none";
  if (!weatherKey.empty()) {
    std::shared_ptr<const Weather> w;
    { std::lock_guard<std::mutex> lock(S.cacheMu); if (auto it = S.weather.find(weatherKey); it != S.weather.end()) w = it->second; }
    if (w) j->weatherCache = "hit";
    else {
      std::string textEpw = epwText;
      const std::string label = epwPart ? req.form.get_file("epw").filename : epwUrl;
      if (!epwPart) {
        fs::path p;
        bool hit = false;
        if (!fetch_cached(S, epwUrl, p, hit, err)) return fail(502, err);
        textEpw = read_file(p);
      }
      auto parsed = std::make_shared<Weather>();
      std::istringstream in(textEpw);
      if (!read_epw(in, label, *parsed, err)) return fail(400, err);
      { std::lock_guard<std::mutex> lock(S.cacheMu); S.weather[weatherKey] = parsed; }
      w = parsed;
      j->weatherCache = "miss";
    }
    j->weather = *w;
    j->haveWeather = true;
  }
  if (const int rc = cli::prepare(a, j->weather, j->haveWeather, err)) return fail(rc == 1 ? 400 : 500, err);
  return sized(*j, a.opt, a.opt.quantities.size(), a.opt.bounces, sensors, context, "pick fewer quantities, one side or fewer receivers", no) ? j : nullptr;
}

// Queues a fresh job (limits checked) or registers a cached one; false with a refusal when the limits say no.
bool submit(Server& S, const std::shared_ptr<Job>& j, Refusal& no) {
  std::lock_guard<std::mutex> lock(S.jobsMu);
  purge(S);
  if (j->state == State::Queued) {
    int mine = 0;
    for (const auto& q : S.queue) mine += q->client == j->client;
    mine += S.running && S.running->client == j->client;
    if (mine >= S.clientJobs) {
      no = {429, "error: " + std::to_string(mine) + " jobs of this client are queued or running (limit " + std::to_string(S.clientJobs) +
                     "); wait for one to finish or DELETE /jobs/{id}\n"};
      return false;
    }
    if (int(S.queue.size()) >= S.maxQueue) { no = {503, "error: the queue is full (" + std::to_string(S.maxQueue) + " jobs); retry shortly\n"}; return false; }
    S.queue.push_back(j);
  }
  S.jobs[j->id] = j;
  S.jobsCv.notify_all();
  return true;
}

// The GPU owner: one job at a time, in submission order.
void worker(Server& S) {
  for (;;) {
    std::shared_ptr<Job> j;
    {
      std::unique_lock<std::mutex> lock(S.jobsMu);
      S.jobsCv.wait(lock, [&] { return !S.queue.empty(); });
      j = S.queue.front();
      S.queue.pop_front();
      j->state = State::Running;
      j->started = std::time(nullptr);
      S.running = j;
      S.jobsCv.notify_all();
    }
    const auto t0 = Clock::now();
    std::fprintf(stderr, "job %.8s running: %zu meshes, %zu rows x %zu columns\n", j->id.c_str(), j->meshes.size(), j->rows, j->cols);
    std::shared_ptr<const Res> body;
    std::string err;
    int status = 500;
    // Everything a run allocates lives in this block: an exception (std::bad_alloc on a model too big for this machine)
    // unwinds it, frees its buffers and ends only this job. The process, its mesh cache and the next jobs go on.
    try {
      // views of the shared cache entries (no copy), names made unique per run exactly as the TS binding's dmeshStems
      // (name, name_2, ...: a suffix taken by another name moves on), so a client knows each mesh's core name
      std::vector<SimulationMeshView> mv;
      mv.reserve(j->meshes.size());
      std::unordered_set<std::string> used;
      const auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
      for (const auto& [mesh, sensor] : j->meshes) {
        SimulationMeshView v{mesh.get(), mesh->name, sensor};
        for (int i = 2; used.count(lower(v.name)); ++i) v.name = mesh->name + "_" + std::to_string(i);
        used.insert(lower(v.name));
        mv.push_back(std::move(v));
      }
      Options opt = j->args.opt;
      views::Options vopt = j->vargs.opt;
      RunOptions& o = j->views ? static_cast<RunOptions&>(vopt) : static_cast<RunOptions&>(opt);
      o.sceneKey = j->sceneKey;
      o.residentScenes = S.gpuScenes;
      o.cancel = &j->cancel;
      o.f32Columns = true;   // what GET /jobs/{id}/values sends: 4 bytes per value, column-major
      o.progress = &j->progress;
      Result r;
      const auto t1 = Clock::now();
      if (j->views ? views::run(mv, vopt, r, err) : run(mv, j->haveWeather ? &j->weather : nullptr, opt, r, err)) {
        const double runS = std::chrono::duration<double>(Clock::now() - t1).count();
        auto res = std::make_shared<Res>();
        res->cols = r.columns.size();
        res->rows = res->cols ? r.f32.size() / res->cols : 0;
        res->scene = r.sceneReused ? "reused" : "built";
        res->weather = j->weatherCache;
        // where the run's time went (the core's stats): the GPU's share of it is trace + bounce + build
        const RunStats& t = r.stats;
        char head[512];
        std::snprintf(head, sizeof head,
                      "\"run_s\": %.3f,\n  \"total_s\": %.3f,\n  \"rows\": %zu,\n  \"cols\": %zu,\n"
                      "  \"timing\": {\"prepMs\": %.1f, \"skyMs\": %.1f, \"buildMs\": %.1f, \"traceMs\": %.1f, \"reduceMs\": %.1f, \"bounceMs\": %.1f, \"totalMs\": %.1f},\n"
                      "  \"gpu\": {\"rays\": %zu, \"launches\": %zu, \"gasBytes\": %zu, \"backend\": ",
                      runS, double(std::time(nullptr) - j->created), res->rows, res->cols, t.prepMs, t.skyMs, t.buildMs, t.traceMs, t.reduceMs,
                      t.bounceMs, runS * 1000, t.rays, t.launches, t.gasBytes);
        const std::string extra = head + json_str(gpu_backend_name()) + "}";   // the backend's name has no fixed length
        views::Field f;
        if (!j->views) res->manifest = cli::manifest_json(r, extra);
        else if (views::field(mv, vopt, f, err)) res->manifest = views::cli::manifest_json(r, vopt, f);   // its extras: below
        else throw std::runtime_error(err);
        res->manifest.erase(res->manifest.find_last_of('}'));   // fields only: view() and POST /run append theirs
        while (!res->manifest.empty() && std::isspace(static_cast<unsigned char>(res->manifest.back()))) res->manifest.pop_back();
        if (j->views) res->manifest += std::string(",\n  ") + extra;   // views' manifest_json takes no extra fields
        res->values = std::move(r.f32);
        body = res;
        std::lock_guard<std::mutex> lock(S.cacheMu);
        const size_t bytes = body->bytes();
        if (bytes <= S.responseCap) {   // only what fits: a result bigger than the cache is never kept twice
          S.responses.emplace_front(j->key, body);
          S.responseBytes += bytes;
          while (S.responseBytes > S.responseCap) { S.responseBytes -= S.responses.back().second->bytes(); S.responses.pop_back(); }
        }
      } else if (out_of_memory(err)) status = 507;
    } catch (const std::bad_alloc&) {
      body = nullptr;
      status = 507;
      err = "out of memory: the server ran out of host memory for this run (" + std::to_string(j->rows) + " rows x " +
            std::to_string(j->cols) + " columns; " + memory_now() + " now)";
    } catch (const std::exception& e) {
      body = nullptr;
      err = std::string("internal: ") + e.what();
    }
    j->meshes.clear();   // the run is over: evicted cache entries can be freed now
    j->meshes.shrink_to_fit();
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    std::lock_guard<std::mutex> lock(S.jobsMu);
    if (body) { j->res = body; j->state = State::Done; std::fprintf(stderr, "job %.8s done in %.1f s\n", j->id.c_str(), s); }
    else if (j->cancel) { j->state = State::Cancelled; j->status = 409; j->error = "error: cancelled"; std::fprintf(stderr, "job %.8s cancelled after %.1f s\n", j->id.c_str(), s); }
    else {
      j->state = State::Error; j->status = status; j->error = "error: " + err;
      std::fprintf(stderr, "job %.8s error %d after %.1f s: %s\n", j->id.c_str(), status, s, err.c_str());
    }
    j->ended = std::time(nullptr);
    S.running = nullptr;
    if (const std::string b = gpu_backend_name(); !b.empty()) S.backend = b;   // /health: known once a run started the GPU
    purge(S);
    S.jobsCv.notify_all();
  }
}

// ---------------------------------------------------------------------------------------------------- agents (--mcp)
// POST /mcp answers the MCP handshake and the tool list from the embedded mcp.json itself and relays each tools/call to
// an app tab (web/src/mcp), which long-polls GET /bridge/next and answers on POST /bridge/result/{id}.
std::string tool_error(const std::string& msg) {   // a CallToolResult the agent can act on
  return "{\"content\": [{\"type\": \"text\", \"text\": " + json_str(msg) + "}], \"isError\": true}";
}

// The tab a call goes to: a live one (a poll open, or one within 5 s), the user's tabs before the hidden instance, then
// the one focused last, then the one seen last; "" when none. Caller holds mcpMu.
std::string target(const Server& S) {
  const auto now = Clock::now();
  const std::pair<const std::string, Tab>* best = nullptr;
  for (const auto& e : S.tabs) {
    const Tab& t = e.second;
    if (!t.parked && now - t.seen > std::chrono::seconds(5)) continue;
    if (!best || std::make_tuple(!t.headless, t.focus, t.seen) > std::make_tuple(!best->second.headless, best->second.focus, best->second.seen)) best = &e;
  }
  return best ? best->first : "";
}

#ifdef _WIN32
// The browser for the hidden instance (and report PDFs) when --browser names none: the App Paths entry of chrome.exe,
// then of msedge.exe, per user before per machine; "" when neither is installed.
fs::path find_browser() {
  for (const wchar_t* exe : {L"chrome.exe", L"msedge.exe"})
    for (const HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
      wchar_t buf[2048];
      DWORD bytes = sizeof buf;   // RRF_RT_REG_SZ takes REG_EXPAND_SZ too, expanded
      const std::wstring key = std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + exe;
      if (RegGetValueW(root, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS) continue;
      std::wstring p = buf;
      if (p.size() > 1 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
      std::error_code ec;
      if (fs::is_regular_file(p, ec)) return p;
    }
  return {};
}

// Starts exe with each argument (UTF-8) quoted (agent.h quote): no console window, no inherited handles (the listening
// socket stays ours), and inside `job` when given, before it can start children of its own. The process handle, or nullptr.
Proc spawn(const fs::path& exe, const std::vector<std::string>& args, std::string& err, HANDLE job = nullptr) {
  std::wstring cmd = quote(exe.wstring());
  for (const auto& a : args) cmd += L" " + quote(fs::u8path(a).wstring());
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
    err = "cannot start " + exe.u8string() + " (error " + std::to_string(GetLastError()) + ")";
    return nullptr;
  }
  if (job && !AssignProcessToJobObject(job, pi.hProcess)) {
    err = "cannot put the browser in a job object (error " + std::to_string(GetLastError()) + ")";
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return nullptr;
  }
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  return pi.hProcess;
}

// p is still running.
bool alive(Proc p) { return p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT; }

// Gives p up to ms to end and ends it then: its exit code, -1 when it had to be ended. p is closed.
// ponytail: TerminateProcess ends the browser process only; its helpers exit when their pipe to it closes (a job
// object, as for the hidden instance, if strays ever show)
int finish(Proc p, int ms) {
  DWORD code = DWORD(-1);
  if (WaitForSingleObject(p, ms) == WAIT_OBJECT_0) GetExitCodeProcess(p, &code);
  else { TerminateProcess(p, 1); WaitForSingleObject(p, 5000); }
  CloseHandle(p);
  return static_cast<int>(code);
}
#else
// The browser for the hidden instance (and report PDFs) when --browser names none: DAYLIGHT_BROWSER, else the first
// Chrome or Chromium on the PATH; "" when there is none.
fs::path find_browser() {
  if (const char* e = std::getenv("DAYLIGHT_BROWSER"); e && *e) return e;
  const char* path = std::getenv("PATH");
  for (const char* name : {"google-chrome", "google-chrome-stable", "chromium", "chromium-browser", "chrome"}) {
    std::istringstream dirs(path ? path : "");
    for (std::string d; std::getline(dirs, d, ':');)
      if (!d.empty() && access((d + "/" + name).c_str(), X_OK) == 0) return d + "/" + name;
  }
  return {};
}

// Starts exe (a path) with args in a process group of its own, behind a watcher process: the watcher ends with the
// browser's exit code, and ends the whole group once this server is gone (even after a crash), as the job object does
// on Windows. None of the server's files stay open in them (the listening socket stays ours). The watcher's pid, which
// is the group's id; 0 when it did not start.
// Three flags for headless Chrome in a container: no use of /dev/shm (64 MB there), software WebGL where no GPU driver
// is mounted, and no sandbox where DAYLIGHT_BROWSER_NO_SANDBOX=1 says the container cannot give it one (the default
// seccomp profile blocks the user namespaces it needs; the browser opens only this server's app and its report pages).
Proc spawn(const fs::path& exe, std::vector<std::string> args, std::string& err) {
  const char* bare = std::getenv("DAYLIGHT_BROWSER_NO_SANDBOX");
  args.insert(args.begin(), {exe.string(), "--disable-dev-shm-usage", "--enable-unsafe-swiftshader"});
  if (bare && std::string(bare) == "1") args.insert(args.begin() + 1, "--no-sandbox");
  std::vector<char*> argv;
  for (std::string& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);
  // The profile is ours alone (one hidden instance, one print at a time), so a lock in it is stale: one left by a killed
  // browser names its host, and in a new container (a new host name) Chrome would refuse the profile for good.
  // The browser's own messages go beside the profile (<profile>.log), the one trace of a browser that does not start.
  // ponytail: the last start's messages, whole; cap the file if a browser ever fills the disk with them
  std::string log = "/dev/null";
  for (const std::string& a : args)
    if (a.rfind("--user-data-dir=", 0) == 0) {
      log = a.substr(16) + ".log";
      std::error_code ec;
      for (const char* f : {"SingletonLock", "SingletonCookie", "SingletonSocket"}) fs::remove(fs::path(a.substr(16)) / f, ec);
    }
  const pid_t server = getpid(), watcher = fork();
  if (watcher < 0) { err = "cannot start " + exe.string() + " (fork: error " + std::to_string(errno) + ")"; return 0; }
  if (watcher == 0) {   // async-signal-safe calls only from here on: the other threads' locks did not come along
    setpgid(0, 0);
    if (close_range(3, ~0U, 0) != 0) for (int fd = 3; fd < 1024; ++fd) close(fd);   // a kernel before 5.9
    const int null = open("/dev/null", O_RDWR), out = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(null, 0); dup2(null, 1); dup2(out < 0 ? null : out, 2);
    const pid_t browser = fork();
    if (browser == 0) { execv(argv[0], argv.data()); _exit(127); }   // 127: exe cannot be run
    int st = 0;
    while (browser > 0 && waitpid(browser, &st, WNOHANG) == 0) {
      if (getppid() != server) kill(0, SIGKILL);   // the server is gone: the browser, its helpers and this watcher end
      usleep(100000);
    }
    _exit(browser > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 126);
  }
  setpgid(watcher, watcher);   // here too: a stop right after the start finds the group
  return watcher;
}

// p is still running (asked without reaping it: its pid stays its group's id until finish()).
bool alive(Proc p) {
  siginfo_t i{};
  return p && waitid(P_PID, static_cast<id_t>(p), &i, WEXITED | WNOHANG | WNOWAIT) == 0 && i.si_pid == 0;
}

// Gives p up to ms to end, then ends its group (a browser past its time, or helpers it left behind): its exit code,
// -1 when it had to be ended.
int finish(Proc p, int ms) {
  const auto end = Clock::now() + std::chrono::milliseconds(ms);
  while (alive(p) && Clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const bool late = alive(p);
  int st = 0;
  kill(-p, SIGKILL);
  waitpid(p, &st, 0);
  return !late && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
#endif

void stop_hidden(Server& S) {   // caller holds mcpMu
#ifdef _WIN32
  if (S.job) CloseHandle(S.job);   // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE: the browser and its children end here
  if (S.hidden) { WaitForSingleObject(S.hidden, 5000); CloseHandle(S.hidden); }   // gone, so a new one can take its profile
  S.job = nullptr;
#else
  if (S.hidden) finish(S.hidden, 0);   // its process group ends here
#endif
  S.hidden = Proc{};
}

// No app tab is open: start ONE headless browser on the app (#headless makes the page a bridge tab of kind headless),
// in a job object (elsewhere: a watched process group), so it ends with the server (even a crash) or when the app picks
// its session up (DELETE /session).
// One that has not polled for a minute (its page crashed, or never reached /bridge/next) is started again. false with
// the agent's next step when that cannot work. Caller holds mcpMu.
// ponytail: a minute without a poll counts as wedged, so a page whose main thread blocks that long restarts too (its
// models lost); raise the minute if that shows
bool start_hidden(Server& S, std::string& why) {
  if (alive(S.hidden) && Clock::now() - S.hiddenSeen < std::chrono::seconds(60)) return true;   // starting, or polled within the minute
  stop_hidden(S);
  if (S.appUrl.empty()) {
    why = "No daylight app tab is open on this machine: ask the user to open the app and keep its tab open (LAN tabs cannot "
          "be driven), or to start daylight_server with --web or --app-url so it can start a hidden instance itself.";
    return false;
  }
  const std::string ask = " ask the user to open " + S.appUrl + " and keep the tab open";
  if (S.browser.empty()) {
    why = "No daylight app tab is open and no Chrome or Edge was found for a hidden instance:" + ask + ", or to start daylight_server with --browser PATH.";
    return false;
  }
  const std::vector<std::string> args{"--headless", "--no-first-run", "--no-default-browser-check",
                                      "--user-data-dir=" + (S.dir / "agent-profile").u8string(), S.appUrl + "#headless"};
#ifdef _WIN32
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
  lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  S.job = CreateJobObjectW(nullptr, nullptr);
  std::string err = "cannot create a job object";
  if (S.job && SetInformationJobObject(S.job, JobObjectExtendedLimitInformation, &lim, sizeof lim)) S.hidden = spawn(S.browser, args, err, S.job);
#else
  std::string err;
  S.hidden = spawn(S.browser, args, err);
#endif
  if (S.hidden) { S.hiddenSeen = Clock::now(); return true; }
  stop_hidden(S);
  why = "No daylight app tab is open and the hidden instance did not start (" + err + "):" + ask + ".";
  return false;
}

// tools/call: queued for the target tab (with none live, one gets 5 s to come back, then the hidden instance is started
// and given up to 30 s to poll) and answered with the tab's CallToolResult, raw. A client that hangs up cancels a call no
// tab has taken yet.
// ponytail: every answer within 55 s (Claude Desktop ends calls at about 60 s; long steps answer `running` in the tab),
// and no re-delivery of a call whose tab closed (the timeout text sends the agent to app_state)
std::string relay(Server& S, const httplib::Request& req, const std::string& params) {
  const auto end = Clock::now() + std::chrono::seconds(55);
  std::unique_lock<std::mutex> lock(S.mcpMu);
  std::string key = target(S), why;
  // a page reloading, or an app tab reconnecting after a server restart (its bridge retries every 3 s), is the user's
  // app: it goes before a hidden instance that would start empty beside it
  for (const auto grace = Clock::now() + std::chrono::seconds(5); key.empty() && Clock::now() < grace && !req.is_connection_closed(); key = target(S))
    S.mcpCv.wait_for(lock, std::chrono::seconds(1));
  if (key.empty()) {
    if (!start_hidden(S, why)) return tool_error(why);
    const auto ready = std::min(end, Clock::now() + std::chrono::seconds(30));
    while ((key = target(S)).empty() && Clock::now() < ready && !req.is_connection_closed()) S.mcpCv.wait_for(lock, std::chrono::seconds(1));
    if (key.empty())
      return tool_error("No daylight app tab is open and the hidden instance (" + S.appUrl + ") did not poll this server (/bridge/next) within 30 s. "
                        "Call again once: it may still be starting, and one that stops polling is started again after a minute. If that fails "
                        "too, its page cannot reach this server: ask the user to open " + S.appUrl + " and keep the tab open, and to check that it "
                        "shows the daylight app, that --app-url names this machine as localhost or 127.0.0.1, and that a dev server forwards "
                        "/bridge to daylight_server.");
  }
  auto c = std::make_shared<Call>();
  c->id = uuid();
  c->params = params;
  S.calls[c->id] = c;
  S.tabs[key].queue.push_back(c);
  S.mcpCv.notify_all();
  while (!c->done && Clock::now() < end && !req.is_connection_closed()) S.mcpCv.wait_for(lock, std::chrono::seconds(1));
  S.calls.erase(c->id);
  if (auto t = S.tabs.find(key); t != S.tabs.end()) t->second.queue.erase(std::remove(t->second.queue.begin(), t->second.queue.end(), c), t->second.queue.end());
  return c->done ? c->result : tool_error("The app did not answer within 55 s; the step may still be running in the app: call app_state.");
}

// ---------------------------------------------------------------------------------------------------- docs pages
// The CDN files are pinned by hash (integrity): these pages share the origin the agent routes trust, so a changed file
// must not run here. A version bump takes new hashes (openssl dgst -sha384 -binary FILE | openssl base64 -A).
const char* const kDocs = R"(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>daylight_server API - Swagger UI</title>
<link rel="stylesheet" href="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5.33.2/swagger-ui.css" integrity="sha384-Ov4/wv3j2bmct8cDc5X4ngJZohVPzEmc6uDPH8WeljUxO5vtoykvMEfbu9Vh6RaW" crossorigin="anonymous"></head>
<body><div id="ui"></div>
<script src="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5.33.2/swagger-ui-bundle.js" integrity="sha384-gNnUp++d7WqR9OKX4OMoUmV2w0JxEs1uu6NPXgcynGClIX5DOu6ol4Lp+lINyZcJ" crossorigin="anonymous"></script>
<script>SwaggerUIBundle({ url: 'openapi.json', dom_id: '#ui', deepLinking: true, displayOperationId: true, defaultModelsExpandDepth: 1 });</script>
</body></html>
)";
const char* const kRedoc = R"(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>daylight_server API - ReDoc</title></head>
<body><redoc spec-url="openapi.json"></redoc>
<script src="https://cdn.jsdelivr.net/npm/redoc@2.5.4/bundles/redoc.standalone.js" integrity="sha384-w447zOpYfw/1Tv/5AK9NfHTlQIqE3RVR6KY62jCyy9zNDgO64cMwGGP1Fj0zJVf5" crossorigin="anonymous"></script>
</body></html>
)";

}  // namespace

// ---------------------------------------------------------------------------------------------------- main
int main(int argc, char** argv) {
  int port = 8080;
  size_t maxMb = 2048;
  std::string web;
  bool mcp = false;
  Server S;
#ifdef _WIN32
  const wchar_t* local = _wgetenv(L"LOCALAPPDATA");   // wide: a user name outside the ANSI code page stays intact
  S.dir = fs::path(local ? local : L".") / "daylight_server";
#else
  const char* xdg = std::getenv("XDG_CACHE_HOME");
  const char* home = std::getenv("HOME");
  S.dir = (xdg && *xdg ? fs::path(xdg) : home && *home ? fs::path(home) / ".cache" : fs::path(".")) / "daylight_server";
  // As PID 1 of a container a signal's default action is off: without a handler `podman stop` waits out its 10 s.
  // ponytail: PID 1 does not reap the browser's orphaned helpers either (zombies, a pid each): run the container with
  // --init, as the README says
  std::signal(SIGTERM, [](int) { _exit(0); });
#endif
  if (const char* t = std::getenv("DAYLIGHT_MCP_TOKEN")) S.token = t;   // the environment, not a flag: argv shows in the process list
  std::string filesRoot;
  for (int i = 1; i < argc; ++i) {
    const std::string f = argv[i];
    auto val = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
    if (f == "--port") port = std::atoi(val());
    else if (f == "--web") web = val();
    else if (f == "--mcp") mcp = true;
    else if (f == "--browser") S.browser = val();
    else if (f == "--files-root") filesRoot = val();
    else if (f == "--app-url") S.appUrl = val();
    else if (f == "--cache") S.dir = val();
    else if (f == "--max-mb") maxMb = static_cast<size_t>(std::atoll(val()));
    else if (f == "--mesh-cache-mb") S.meshCap = static_cast<size_t>(std::atoll(val())) << 20;
    else if (f == "--client-jobs") S.clientJobs = std::max(1, std::atoi(val()));
    else if (f == "--max-queue") S.maxQueue = std::max(1, std::atoi(val()));
    else if (f == "--job-ttl-min") S.ttlMin = std::max(1, std::atoi(val()));
    else if (f == "--gpu-scenes") S.gpuScenes = std::max(1, std::atoi(val()));
    else if (f == "--results-mb") S.resultCap = static_cast<size_t>(std::atoll(val())) << 20;
    else {
      std::fprintf(stderr, "usage: daylight_server [--port 8080] [--web DIR] [--cache DIR] [--max-mb 2048] [--mesh-cache-mb 2048]\n"
                           "                       [--client-jobs 2] [--max-queue 32] [--job-ttl-min 15] [--results-mb 1024] [--gpu-scenes 4]\n"
                           "                       [--mcp] [--browser PATH] [--app-url URL] [--files-root DIR]\n"
                           "environment: DAYLIGHT_MCP_TOKEN (remote agents: Authorization: Bearer <token> on /mcp and GET /reports),\n"
                           "             DAYLIGHT_BACKEND=auto|optix|cuda (the core's ray tracing backend)\n");
      return 1;
    }
  }
  if (!filesRoot.empty()) {
    std::error_code re;
    S.filesRoot = fs::canonical(fs::u8path(filesRoot), re);
    if (re || !fs::is_directory(S.filesRoot, re)) { std::fprintf(stderr, "error: --files-root %s is not a directory\n", filesRoot.c_str()); return 1; }
  }
  // A last word before the process ends on an exception nothing caught (the job worker and the handlers catch theirs).
  std::set_terminate([] {
    try { if (auto ep = std::current_exception()) std::rethrow_exception(ep); }
    catch (const std::exception& e) { std::fprintf(stderr, "daylight_server: fatal: uncaught exception: %s\n", e.what()); }
    catch (...) { std::fprintf(stderr, "daylight_server: fatal: uncaught exception\n"); }
    std::abort();
  });
  if (mcp && S.browser.empty()) S.browser = find_browser();
  if (S.appUrl.empty() && !web.empty()) S.appUrl = "http://127.0.0.1:" + std::to_string(port) + "/";
  // POST /mcp answers from the embedded mcp.json (tools, instructions) and openapi.json (version), as raw JSON tokens.
  const std::string mcpDoc(reinterpret_cast<const char*>(mcp_json), mcp_json_len), api(reinterpret_cast<const char*>(openapi_json), openapi_json_len);
  const std::string tools = member(mcpDoc, "tools"), instructions = member(mcpDoc, "instructions"), version = member(member(api, "info"), "version");
  std::vector<std::string> names;   // the tools' names as raw tokens ("app_state"): tools/call answers others -32602
  for (const std::string& t : elements(tools)) names.push_back(member(t, "name"));
  if (names.empty() || std::find(names.begin(), names.end(), "") != names.end() || instructions.empty() || instructions[0] != '"' || version.empty()) {
    std::fprintf(stderr, "error: the embedded mcp.json lacks tools or instructions (or openapi.json info.version); fix it and rebuild\n");
    return 1;
  }
  std::error_code ec;
  fs::create_directories(S.dir, ec);
  if (cudaDeviceProp p{}; cudaGetDeviceProperties(&p, 0) == cudaSuccess) S.gpu = p.name;

  httplib::Server svr;
  svr.new_task_queue = [] { return new httplib::ThreadPool(16, 128); };   // long polls and waiting /run calls never starve uploads
  svr.set_payload_max_length(maxMb << 20);
  // A busy client (a tab building upload bodies, a paging machine, a long GC) can pause mid-request for seconds: httplib's
  // 5 s default would cut an upload or a big /values answer off ("fetch failed" after thousands of PUTs).
  svr.set_read_timeout(60, 0);
  svr.set_write_timeout(60, 0);
  // The page's USD viewer runs a threaded wasm core (SharedArrayBuffer): its files must come cross-origin isolated.
  const httplib::Headers isolation{{"Cross-Origin-Opener-Policy", "same-origin"}, {"Cross-Origin-Embedder-Policy", "require-corp"}};
  if (!web.empty() && !svr.set_mount_point("/", web, isolation)) { std::fprintf(stderr, "error: --web %s is not a directory\n", web.c_str()); return 1; }
  svr.set_logger([](const httplib::Request& req, const httplib::Response& res) {
    if (res.status == 204 && req.path == "/bridge/next") return;   // an idle poll: one per open app tab every 25 s
    // a model's uploads (one per mesh, 14k for a big one) and job polls: only failures are worth a line
    if (res.status / 100 == 2 && (req.path.rfind("/mesh", 0) == 0 || (req.method == "GET" && req.path.rfind("/jobs/", 0) == 0))) return;
    std::fprintf(stderr, "%s %s -> %d\n", req.method.c_str(), req.path.c_str(), res.status);
  });
  // A handler that throws (std::bad_alloc on a huge upload or answer) gets an answer instead of an empty 500.
  svr.set_exception_handler([](const httplib::Request&, httplib::Response& res, std::exception_ptr ep) {
    try { std::rethrow_exception(ep); }
    catch (const std::bad_alloc&) { text(res, 507, "error: out of memory: the server has no memory left for this request (" + memory_now() + ")\n"); }
    catch (const std::exception& e) { text(res, 500, std::string("error: internal: ") + e.what() + "\n"); }
    catch (...) { text(res, 500, "error: internal\n"); }
  });
  // Agent routes (/mcp, /bridge/*, /files, /reports*, /session): 404 without --mcp, and only this machine may use them
  // (agent.h local_request). With DAYLIGHT_MCP_TOKEN set, an agent elsewhere that sends the token may call POST /mcp and
  // read the reports (GET /reports*): its calls go where a local agent's go (an app tab open on this machine, else the
  // hidden instance; in a container only the hidden instance can be a tab), and /bridge, /files and /session stay this
  // machine's. This runs before a body is read and before the --web files.
  svr.set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
    const auto under = [&](std::string_view p) { return req.path.compare(0, p.size(), p) == 0 && (req.path.size() == p.size() || req.path[p.size()] == '/'); };
    if (!under("/mcp") && !under("/bridge") && !under("/files") && !under("/reports") && !under("/session")) return httplib::Server::HandlerResponse::Unhandled;
    // GET /mcp too: an MCP client asks for an event stream first and takes the route's 405 as "none", a 403 as a failure
    const bool remote = (((req.method == "POST" || req.method == "GET") && under("/mcp")) || (req.method == "GET" && under("/reports"))) &&
                        bearer(req.get_header_value("Authorization"), S.token);
    if (!mcp) text(res, 404, "error: agent routes are off (start daylight_server with --mcp)\n");
    else if (!remote && !local_request(req.remote_addr, req.headers, req.method == "POST" && (under("/mcp") || under("/bridge"))))
      text(res, 403, "error: agent routes answer only on this machine (Host localhost, 127.0.0.1 or [::1]; same origin; no proxy; "
                     "JSON bodies as Content-Type: application/json), or to POST /mcp and GET /reports with the server's "
                     "DAYLIGHT_MCP_TOKEN as Authorization: Bearer <token>\n");
    else return httplib::Server::HandlerResponse::Unhandled;
    return httplib::Server::HandlerResponse::Handled;
  });

  // ---- meta
  // agents: whether this request may use the agent routes; the web app starts its side of them (bridge, reports) only then
  svr.Get("/health", [&](const httplib::Request& req, httplib::Response& res) {
    const bool agents = mcp && local_request(req.remote_addr, req.headers, false);
    std::lock_guard<std::mutex> lock(S.jobsMu);
    purge(S);
    json(res, 200, "{\"status\": \"ok\", \"gpu\": " + json_str(S.gpu) + ", \"backend\": " + json_str(S.backend) + ", \"queued\": " + std::to_string(S.queue.size()) +
                       ", \"running\": " + (S.running ? "true" : "false") + ", \"jobs_retained\": " + std::to_string(S.jobs.size()) +
                       ", \"agents\": " + (agents ? "true" : "false") + "}");
  });
  svr.Get("/openapi.json", [](const httplib::Request&, httplib::Response& res) {
    res.set_content(std::string(reinterpret_cast<const char*>(openapi_json), openapi_json_len), "application/json");
  });
  svr.Get("/llms.txt", [](const httplib::Request&, httplib::Response& res) {
    res.set_content(std::string(reinterpret_cast<const char*>(llms_txt), llms_txt_len), "text/plain; charset=utf-8");
  });
  // the CLI's -h text: the one list of the flags a job's args take, with defaults and examples
  svr.Get(R"(/usage/(daylight|views))", [](const httplib::Request& req, httplib::Response& res) {
    text(res, 200, req.matches[1] == "views" ? views::cli::kUsage : cli::kUsage);
  });
  svr.Get("/docs", [](const httplib::Request&, httplib::Response& res) { res.set_content(kDocs, "text/html; charset=utf-8"); });
  svr.Get("/redoc", [](const httplib::Request&, httplib::Response& res) { res.set_content(kRedoc, "text/html; charset=utf-8"); });
  if (web.empty()) svr.Get("/", [](const httplib::Request&, httplib::Response& res) { res.set_redirect("/docs"); });

  // ---- meshes
  svr.Get(R"(/mesh/([A-Za-z0-9-]{1,64}))", [&](const httplib::Request& req, httplib::Response& res) {
    std::lock_guard<std::mutex> lock(S.meshMu);
    res.status = S.meshes.count(req.matches[1]) ? 204 : 404;
  });
  svr.Put(R"(/mesh/([A-Za-z0-9-]{1,64}))", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1];
    const std::string nm = sanitise(req.has_param("name") ? req.get_param_value("name") : id);
    std::vector<SimulationMesh> ms;
    std::string err;
    if (!read_dmesh(req.body.data(), req.body.size(), nm, ms, err)) return text(res, 400, "error: " + err + "\n");
    if (ms.empty()) return text(res, 400, "error: " + nm + ": mesh has no faces\n");
    auto mesh = std::make_shared<const SimulationMesh>(std::move(ms[0]));   // parsed outside the lock
    std::lock_guard<std::mutex> lock(S.meshMu);
    if (auto it = S.meshes.find(id); it != S.meshes.end()) { S.meshBytes -= it->second.bytes; S.meshes.erase(it); }
    // ponytail: RAM LRU, meshes come back after a restart with one PUT round trip; a disk cache if that ever hurts
    while (S.meshBytes + req.body.size() > S.meshCap && !S.meshes.empty()) {
      auto oldest = S.meshes.begin();
      for (auto j = S.meshes.begin(); j != S.meshes.end(); ++j) if (j->second.used < oldest->second.used) oldest = j;
      S.meshBytes -= oldest->second.bytes;
      S.meshes.erase(oldest);
    }
    S.meshBytes += req.body.size();
    S.meshes[id] = MeshEntry{mesh, req.body.size(), ++S.tick};
    res.status = 204;
  });
  // Which of these mesh ids the server lacks, in request order: a client uploads only those (with content-hash ids a
  // reload or a second run sends no geometry). The ids found count as used for the mesh cache's LRU.
  svr.Post("/meshes/missing", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string ids = member(req.body, "ids");
    const std::vector<std::string> tokens = elements(ids);
    if (tokens.empty() && ids != "[]") return text(res, 400, "error: the body is {\"ids\": [\"<mesh id>\", ...]}\n");
    std::string out = "{\"missing\": [";
    bool none = true;
    std::lock_guard<std::mutex> lock(S.meshMu);
    for (const std::string& t : tokens) {
      const std::string id = t.size() >= 2 && t.front() == '"' && t.back() == '"' ? t.substr(1, t.size() - 2) : std::string();
      if (!valid_id(id)) return text(res, 400, "error: bad mesh id " + t.substr(0, 80) + "\n");
      if (auto it = S.meshes.find(id); it != S.meshes.end()) { it->second.used = ++S.tick; continue; }
      out += (none ? "\"" : ", \"") + id + "\"";
      none = false;
    }
    json(res, 200, out + "]}");
  });

  // ---- weather downloads
  svr.Get("/proxy", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string url = req.get_param_value("url");
    if (!allowed(url)) return text(res, 400, "error: url not in the allowlist\n");
    fs::path p;
    bool hit = false;
    std::string err;
    if (!fetch_cached(S, url, p, hit, err)) return text(res, 502, "error: " + err + "\n");
    res.set_header("Cache-Control", "max-age=86400");
    res.set_header("X-Daylight-Cache", hit ? "hit" : "miss");
    res.set_content(read_file(p), url.find(".geojson") != std::string::npos ? "application/geo+json" : "text/plain");
  });

  // ---- jobs
  const auto refuse = [](httplib::Response& res, const Refusal& no) {
    res.status = no.status;
    if (no.status == 429 || no.status == 503) res.set_header("Retry-After", no.status == 429 ? "5" : "10");
    res.set_content(no.body, no.type);
  };
  svr.Post("/jobs", [&](const httplib::Request& req, httplib::Response& res) {
    Refusal no;
    auto j = make_job(S, req, no);
    if (!j || !submit(S, j, no)) return refuse(res, no);
    std::lock_guard<std::mutex> lock(S.jobsMu);
    json(res, j->state == State::Done ? 200 : 202, view(S, *j, req.get_param_value("inline") == "1"));
    res.set_header("Location", "/jobs/" + j->id);
  });
  svr.Get("/jobs", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string me = client_of(req);
    std::lock_guard<std::mutex> lock(S.jobsMu);
    std::string mine;
    for (const auto& [id, j] : S.jobs)
      if (j->client == me) mine += (mine.empty() ? "" : ", ") + std::string("{\"id\": ") + json_str(j->id) + ", \"state\": \"" + name(j->state) + "\", \"position\": " + std::to_string(position(S, *j)) + "}";
    json(res, 200, "{\"queued\": " + std::to_string(S.queue.size()) + ", \"running\": " + (S.running ? "true" : "false") + ", \"yours\": [" + mine + "]}");
  });
  svr.Get(R"(/jobs/([0-9a-f-]{36}))", [&](const httplib::Request& req, httplib::Response& res) {
    const int wait = std::min(30, std::max(0, req.has_param("wait") ? std::atoi(req.get_param_value("wait").c_str()) : 0));
    std::unique_lock<std::mutex> lock(S.jobsMu);
    purge(S);
    auto it = S.jobs.find(req.matches[1]);
    if (it == S.jobs.end()) return text(res, 404, "error: no such job (finished jobs are kept " + std::to_string(S.ttlMin) + " minutes)\n");
    auto j = it->second;
    if (wait > 0 && !finished(j->state)) {   // long poll: return as soon as the state or the queue position changes
      const State s0 = j->state;
      const int p0 = position(S, *j);
      // a running job answers within 2 s, so its progress and ETA reach the client while it runs
      const int w = j->state == State::Running ? std::min(wait, 2) : wait;
      S.jobsCv.wait_for(lock, std::chrono::seconds(w), [&] { return j->state != s0 || position(S, *j) != p0; });
    }
    json(res, 200, view(S, *j, req.get_param_value("inline") == "1"));
  });
  // The values of a done job: float32 little-endian, column-major [cols][rows] (?col=k: that column), as kept, streamed in
  // 1 MiB slices from the shared result (httplib answers Range requests itself).
  svr.Get(R"(/jobs/([0-9a-f-]{36})/values)", [&](const httplib::Request& req, httplib::Response& res) {
    std::shared_ptr<const Res> r;
    {
      std::lock_guard<std::mutex> lock(S.jobsMu);
      purge(S);
      auto it = S.jobs.find(req.matches[1]);
      if (it == S.jobs.end()) return text(res, 404, "error: no such job (results are kept " + std::to_string(S.ttlMin) + " minutes, the oldest go first past --results-mb)\n");
      if (it->second->state != State::Done || !it->second->res) return text(res, 409, "error: the job is " + std::string(name(it->second->state)) + ", not done\n");
      r = it->second->res;
    }
    size_t first = 0, count = r->cols;
    if (req.has_param("col")) {
      const std::string k = req.get_param_value("col");
      char* end = nullptr;
      const unsigned long long c = std::strtoull(k.c_str(), &end, 10);
      if (k.empty() || *end || c >= r->cols) return text(res, 400, "error: col must be 0.." + std::to_string(r->cols ? r->cols - 1 : 0) + "\n");
      first = size_t(c);
      count = 1;
    }
    const char* base = reinterpret_cast<const char*>(r->values.data() + first * r->rows);
    res.set_content_provider(count * r->rows * sizeof(float), "application/octet-stream", [r, base](size_t offset, size_t length, httplib::DataSink& sink) {
      return sink.write(base + offset, std::min(length, size_t(1) << 20));
    });
  });
  svr.Delete(R"(/jobs/([0-9a-f-]{36}))", [&](const httplib::Request& req, httplib::Response& res) {
    std::lock_guard<std::mutex> lock(S.jobsMu);
    auto it = S.jobs.find(req.matches[1]);
    if (it == S.jobs.end()) return text(res, 404, "error: no such job\n");
    auto j = it->second;
    if (j->state == State::Queued) {
      for (auto q = S.queue.begin(); q != S.queue.end(); ++q) if (*q == j) { S.queue.erase(q); break; }
      j->state = State::Cancelled; j->status = 409; j->error = "error: cancelled"; j->ended = std::time(nullptr);
      j->meshes.clear();   // never runs: its meshes need not outlive the cache
      j->meshes.shrink_to_fit();
      S.jobsCv.notify_all();
    } else if (j->state == State::Running) j->cancel = true;   // the worker stops at the next chunk and marks it cancelled
    json(res, 200, view(S, *j));
  });

  // ---- synchronous run: submit + wait, the original API (curl, simple clients)
  svr.Post("/run", [&](const httplib::Request& req, httplib::Response& res) {
    Refusal no;
    auto j = make_job(S, req, no);
    if (!j) return refuse(res, no);
    if (j->rows * j->cols > kInlineValues)   // this answer carries its values inline: big ones go through POST /jobs
      return text(res, 413, "error: " + std::to_string(j->rows) + " rows x " + std::to_string(j->cols) + " columns = " + std::to_string(j->rows * j->cols) +
                                " values, over the " + std::to_string(kInlineValues) + " POST /run answers inline; use POST /jobs and GET /jobs/{id}/values\n");
    if (!submit(S, j, no)) return refuse(res, no);
    std::unique_lock<std::mutex> lock(S.jobsMu);
    S.jobsCv.wait(lock, [&] { return finished(j->state); });
    if (j->state == State::Done) return json(res, 200, "{" + result_fields(*j, true) + "\n}\n");
    text(res, j->status, j->error + "\n");
  });

  // ---- analysis sets: the web app's saved setups (roles, settings, result choices) and its combined views, one JSON
  // object each in <cache>/sets/<id>.json, for every client of this server: no --mcp and no local-only gate, so the
  // browsers on other machines share them. At most 256 KB each and 500 in all; the app checks what it reads.
  // ponytail: no owner and no version check, the last PUT wins; add an updated stamp check if users overwrite each other
  constexpr size_t kSetBytes = size_t(256) << 10, kMaxSets = 500;
  std::error_code setsEc;
  const fs::path sets = fs::absolute(S.dir, setsEc) / "sets";
  const auto setId = [](const fs::path& p) {   // a stored set's id: <id>.json with an id the routes take, else ""
    const std::string id = p.stem().u8string();
    const bool ok = p.extension() == ".json" && !id.empty() && id.size() <= 64 &&
                    std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
    return ok ? id : std::string();
  };
  svr.Get("/sets", [&](const httplib::Request&, httplib::Response& res) {
    std::string list;
    std::error_code fe;
    std::lock_guard<std::mutex> lock(S.setMu);
    for (fs::directory_iterator it(sets, fe), end; !fe && it != end; it.increment(fe)) {
      const std::string id = setId(it->path());
      std::error_code ee;
      if (id.empty() || !fs::is_regular_file(it->path(), ee)) continue;
      // as a JSON string: one damaged file cannot break the list (the app parses each set by itself)
      list += std::string(list.empty() ? "" : ", ") + "{\"id\": " + json_str(id) + ", \"spec\": " + json_str(read_file(it->path())) + "}";
    }
    json(res, 200, "[" + list + "]");
  });
  svr.Put(R"(/sets/([a-z0-9-]{1,64}))", [&](const httplib::Request& req, httplib::Response& res) {
    if (req.body.size() > kSetBytes) return text(res, 413, "error: a set is at most 256 KB\n");
    if (!is_object(req.body)) return text(res, 400, "error: the body is one JSON object (the set)\n");
    const std::string id = req.matches[1];
    const fs::path file = sets / (id + ".json"), part = sets / (id + ".json.part");
    std::lock_guard<std::mutex> lock(S.setMu);
    std::error_code de, se, re;
    fs::create_directories(sets, de);
    if (!fs::is_regular_file(file, se)) {   // a new set: within the count
      size_t n = 0;
      std::error_code fe;
      for (fs::directory_iterator it(sets, fe), end; !fe && it != end; it.increment(fe)) n += !setId(it->path()).empty();
      if (n >= kMaxSets) return text(res, 409, "error: the server keeps at most " + std::to_string(kMaxSets) + " sets: delete some first\n");
    }
    const bool written = write_file(part, req.body);   // then renamed: a crash mid-write leaves the old set whole
    if (written) fs::rename(part, file, re);
    if (!written || re) return text(res, 500, "error: cannot store " + file.u8string() + "\n");
    res.status = 204;
  });
  svr.Delete(R"(/sets/([a-z0-9-]{1,64}))", [&](const httplib::Request& req, httplib::Response& res) {
    const fs::path file = sets / (std::string(req.matches[1]) + ".json");
    std::lock_guard<std::mutex> lock(S.setMu);
    std::error_code se, re;
    if (!fs::is_regular_file(file, se)) return text(res, 404, "error: no such set\n");
    if (!fs::remove(file, re) || re) return text(res, 500, "error: cannot delete " + file.u8string() + "\n");
    res.status = 204;
  });

  // ---- agents (--mcp; this machine only, see the gate above). MCP over HTTP with JSON answers (no SSE, no sessions):
  // revisions 2025-11-25, 2025-06-18 and 2025-03-26. JSON-RPC errors come with HTTP 200, ids are echoed as raw tokens.
  svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
    const auto known = [](const std::string& v) { return v == "2025-11-25" || v == "2025-06-18" || v == "2025-03-26"; };
    const std::string method = member(req.body, "method"), id = member(req.body, "id"), pv = req.get_header_value("MCP-Protocol-Version");
    if (method != "\"initialize\"" && !pv.empty() && !known(pv))   // a newer client's probe: the 400 makes it fall back to initialize
      return text(res, 400, "error: MCP-Protocol-Version " + pv + " is not supported (2025-11-25, 2025-06-18, 2025-03-26)\n");
    const auto invalid = [&](int code, const std::string& msg) {   // a message this server cannot take: no id to answer
      json(res, 400, "{\"jsonrpc\": \"2.0\", \"id\": null, \"error\": {\"code\": " + std::to_string(code) + ", \"message\": " + json_str(msg) + "}}");
    };
    // ponytail: no batches, though 2025-03-26 has them (no MCP client sends one; 2025-06-18 dropped them)
    if (!is_object(req.body))
      return req.body[ws(req.body, 0)] == '[' ? invalid(-32600, "Invalid Request: one JSON-RPC message per POST, no batches")
                                              : invalid(-32700, "Parse error: the body is not one JSON object");
    if (method.size() < 2 || method[0] != '"' || (!id.empty() && id[0] != '"' && id[0] != '-' && !std::isdigit(static_cast<unsigned char>(id[0]))))
      return invalid(-32600, "Invalid Request: a method, and an id that is a string or a number (a notification has none)");
    if (id.empty()) { res.status = 202; return; }   // a notification; notifications/cancelled too: hanging up cancels
    const auto answer = [&](const std::string& result) { json(res, 200, "{\"jsonrpc\": \"2.0\", \"id\": " + id + ", \"result\": " + result + "}"); };
    const auto rpcError = [&](int code, const std::string& msg) {
      json(res, 200, "{\"jsonrpc\": \"2.0\", \"id\": " + id + ", \"error\": {\"code\": " + std::to_string(code) + ", \"message\": " + json_str(msg) + "}}");
    };
    if (method == "\"initialize\"") {
      const std::string asked = member(member(req.body, "params"), "protocolVersion");
      return answer("{\"protocolVersion\": " + (asked.size() > 2 && known(asked.substr(1, asked.size() - 2)) ? asked : std::string("\"2025-11-25\"")) +
                    ", \"capabilities\": {\"tools\": {}}, \"serverInfo\": {\"name\": \"daylight_server\", \"version\": " + version +
                    "}, \"instructions\": " + instructions + "}");
    }
    if (method == "\"ping\"") return answer("{}");
    if (method == "\"tools/list\"") return answer("{\"tools\": " + tools + "}");
    if (method != "\"tools/call\"") return rpcError(-32601, "Method not found: " + method.substr(1, method.size() - 2));
    std::string params = member(req.body, "params");
    const std::string tool = member(params, "name");
    if (tool.size() < 2 || tool[0] != '"') return rpcError(-32602, "Invalid params: tools/call takes {name, arguments}");
    if (std::find(names.begin(), names.end(), tool) == names.end()) return rpcError(-32602, "Unknown tool: " + tool.substr(1, tool.size() - 2));
    if (member(params, "arguments").empty())   // some clients leave it out for a tool without arguments
      params = "{\"arguments\": {}" + std::string(params[ws(params, 1)] == '}' ? "" : ", ") + params.substr(1);
    answer(relay(S, req, params));
  });
  svr.Get("/mcp", [](const httplib::Request&, httplib::Response& res) {
    res.set_header("Allow", "POST");
    text(res, 405, "error: POST JSON-RPC messages to /mcp; this server opens no SSE stream\n");
  });
  // The app tab's side: one long poll always open per page load (X-Client-Id), answered with the next call for that tab.
  // wait=0 is a ping (liveness, focus=1 when the window has focus) and never hands out a call.
  svr.Get("/bridge/next", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string me = req.get_header_value("X-Client-Id");
    if (!valid_id(me)) return text(res, 400, "error: X-Client-Id must be this page load's id ([A-Za-z0-9-], 1-64 characters)\n");
    const int wait = std::min(25, std::max(0, std::atoi(req.get_param_value("wait").c_str())));
    std::unique_lock<std::mutex> lock(S.mcpMu);
    const auto now = Clock::now();
    Tab& t = S.tabs[me];   // a reference into the map stays valid while other tabs are erased
    t.seen = now;
    if (req.get_param_value("focus") == "1") t.focus = now;
    t.headless = req.get_param_value("kind") == "headless";
    if (t.headless) S.hiddenSeen = now;   // start_hidden restarts one silent for a minute
    // a user's tab is here, and calls go to it now: a hidden instance with nothing to hand over (no session: it changed
    // nothing) and no call on its way ends (one started while this tab reconnected; one that only answered questions)
    else if (S.hidden && S.session.empty() && S.calls.empty()) stop_hidden(S);
    for (auto it = S.tabs.begin(); it != S.tabs.end();)   // tabs gone for a minute
      if (!it->second.parked && it->second.queue.empty() && now - it->second.seen > std::chrono::seconds(60)) it = S.tabs.erase(it);
      else ++it;
    S.mcpCv.notify_all();   // a relay waiting for a tab (the hidden instance starting) looks again
    if (wait == 0) { res.status = 204; return; }
    ++t.parked;
    while (t.queue.empty() && Clock::now() < now + std::chrono::seconds(wait) && !req.is_connection_closed()) S.mcpCv.wait_for(lock, std::chrono::seconds(1));
    --t.parked;
    const bool closed = req.is_connection_closed();   // the tab closed or reloaded: no longer a target (its next poll says otherwise)
    t.seen = closed ? Clock::time_point{} : Clock::now();
    if (t.queue.empty() || closed) { res.status = 204; return; }   // a closed poll leaves the call queued
    const auto c = t.queue.front();
    t.queue.pop_front();
    json(res, 200, "{\"id\": " + json_str(c->id) + ", \"params\": " + c->params + "}");
  });
  svr.Post(R"(/bridge/result/([0-9a-f-]{36}))", [&](const httplib::Request& req, httplib::Response& res) {
    if (!is_object(req.body)) return text(res, 400, "error: the body is one CallToolResult object\n");
    std::lock_guard<std::mutex> lock(S.mcpMu);
    auto it = S.calls.find(req.matches[1]);
    if (it == S.calls.end() || it->second->done) return text(res, 404, "error: no such call (answered already, or past its 55 s)\n");
    it->second->result = req.body;
    it->second->done = true;
    S.mcpCv.notify_all();
    res.status = 204;
  });
  // Open by path: one file's bytes, or a folder's model files (recursive) for the tab to fetch one after another.
  svr.Get("/files", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string arg = req.get_param_value("path");
    if (!local_path(arg))
      return text(res, 400, "error: path must be an absolute local path such as C:\\models\\house.usdz or /data/house.usdz (no network or device paths)\n");
    const fs::path p = fs::u8path(arg);
    const size_t cap = maxMb << 20;
    std::error_code fe;
    // --files-root: the file or folder itself, as it resolves (links followed), lies inside it; what a folder lists does
    // too (below: no links are followed there)
    if (!S.filesRoot.empty() && !inside(fs::weakly_canonical(p, fe), S.filesRoot))
      return text(res, 403, "error: this server opens files under " + S.filesRoot.u8string() + " only (--files-root)\n");
    if (fs::is_regular_file(p, fe)) {
      // checked as the file it opens: a symlink, or an 8.3 short name such as SECRE~1.PNG, by its target's long name (a
      // mapped network drive resolves to its share, which serves as before)
      // ponytail: a hard link cannot be told from its target cheaply, so one in a model folder serves that file
      const fs::path real = fs::canonical(p, fe);
      if (fe || !served_ext(real.extension().u8string()))
        return text(res, 400, "error: not a model, texture or weather file (.usd .usda .usdc .usdz .glb .gltf .obj .mtl .bin .png .jpg .jpeg .webp .exr .hdr .epw)\n");
      if (fs::file_size(real, fe) > cap) return text(res, 400, "error: the file is over --max-mb " + std::to_string(maxMb) + "\n");
      return res.set_file_content(real.u8string(), "application/octet-stream");
    }
    if (!fs::is_directory(p, fe)) return text(res, 404, "error: no such file or folder: " + arg + "\n");
    std::string files;
    size_t count = 0, bytes = 0;
    // no dot or __MACOSX entries (the Model panel skips them too); directory symlinks and junctions are not followed, and
    // file symlinks are left out (they may point anywhere)
    for (fs::recursive_directory_iterator it(p, fs::directory_options::skip_permission_denied, fe), done; !fe && it != done; it.increment(fe)) {
      const std::string leaf = it->path().filename().u8string();
      if (leaf.rfind('.', 0) == 0 || leaf == "__MACOSX") { it.disable_recursion_pending(); continue; }
      std::error_code ee;   // a broken link skips its entry, not the rest of the folder
      if (it->is_symlink(ee) || !it->is_regular_file(ee) || !served_ext(it->path().extension().u8string())) continue;
      const uintmax_t size = it->file_size(ee);
      if (ee) continue;
      bytes += static_cast<size_t>(size);
      if (++count > 2000 || bytes > cap)
        return text(res, 400, "error: " + arg + " holds over 2000 model files or " + std::to_string(maxMb) + " MB: open a subfolder or single files\n");
      files += std::string(files.empty() ? "" : ", ") + "{\"path\": " + json_str(it->path().lexically_relative(p).generic_u8string()) +
               ", \"bytes\": " + std::to_string(size) + "}";
    }
    json(res, 200, "{\"path\": " + json_str(p.u8string()) + ", \"files\": [" + files + "]}");
  });
  // Reports, one folder each under <cache>/reports/<id>: report.json (the spec the app saves and the user edits there),
  // index.html (the page the app renders from it) and report.pdf (that page printed by a headless browser). Absolute: the
  // browser takes file:/// URLs and an absolute --print-to-pdf path (a relative one prints nothing).
  const fs::path reports = fs::absolute(S.dir, ec) / "reports";
  svr.Get("/reports", [&](const httplib::Request&, httplib::Response& res) {
    std::string list;
    std::error_code fe;
    std::lock_guard<std::mutex> lock(S.repMu);
    for (fs::directory_iterator it(reports, fe), end; !fe && it != end; it.increment(fe)) {
      const std::string id = it->path().filename().u8string();
      std::error_code ee;
      if (!valid_id(id) || !fs::is_regular_file(it->path() / "report.json", ee)) continue;
      // the spec as a JSON string: one damaged file cannot break the list (the app parses each spec by itself)
      list += std::string(list.empty() ? "" : ", ") + "{\"id\": " + json_str(id) + ", \"pdf\": " +
              (fs::is_regular_file(it->path() / "report.pdf", ee) ? "true" : "false") + ", \"spec\": " + json_str(read_file(it->path() / "report.json")) + "}";
    }
    json(res, 200, "[" + list + "]");
  });
  svr.Put(R"(/reports/([a-z0-9-]{1,64}))", [&](const httplib::Request& req, httplib::Response& res) {
    if (req.body.size() > (size_t(1) << 20)) return text(res, 413, "error: a report spec is at most 1 MB\n");
    if (!is_object(req.body)) return text(res, 400, "error: the body is one JSON object (the report spec)\n");
    const fs::path dir = reports / std::string(req.matches[1]), part = dir / "report.json.part";
    std::error_code fe;
    std::lock_guard<std::mutex> lock(S.repMu);
    fs::create_directories(dir, fe);
    const bool written = write_file(part, req.body);   // then renamed: a crash mid-write leaves the old spec whole
    if (written) fs::rename(part, dir / "report.json", fe);
    if (!written || fe) return text(res, 500, "error: cannot store " + (dir / "report.json").u8string() + "\n");
    res.status = 204;
  });
  svr.Delete(R"(/reports/([a-z0-9-]{1,64}))", [&](const httplib::Request& req, httplib::Response& res) {
    const fs::path dir = reports / std::string(req.matches[1]);
    std::error_code fe;
    std::lock_guard<std::mutex> lock(S.repMu);
    if (!fs::is_directory(dir, fe)) return text(res, 404, "error: no such report\n");
    fs::remove(dir / "report.pdf", fe);   // first: a PDF open in a viewer refuses, and the report stays whole
    if (!fe) fs::remove_all(dir, fe);
    if (fe) return text(res, 409, "error: the report's PDF is open in another program or printing: close it and delete again\n");
    res.status = 204;
  });
  // Prints the page the app rendered (self-contained: CSS, fonts and images inline) to PDF with the browser in headless
  // mode, one print at a time, and answers where the PDF is, its pages and fonts (fallback: faces kit-ui does not ship).
  svr.Post(R"(/reports/([a-z0-9-]{1,64})/pdf)", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1];
    const fs::path dir = reports / id, page = dir / "index.html", tmp = dir / "report.new.pdf", out = dir / "report.pdf";
    std::error_code fe;
    if (!fs::is_regular_file(dir / "report.json", fe)) return text(res, 404, "error: no such report: save its spec first (PUT /reports/{id})\n");
    if (S.browser.empty()) return text(res, 500, "error: no Chrome or Edge found to print the PDF: start daylight_server with --browser PATH\n");
    std::lock_guard<std::mutex> lock(S.pdfMu);
    fs::remove(tmp, fe);   // a stale one would pass the %PDF- check below
    // The browser opens the page as file:// with scripts on, where a frame, an object or a script could put any local file
    // into the PDF: a CSP in front lets it load only what it carries inline (styles, data: images and fonts). Its own
    // doctype comes after it and is ignored, its <html> attributes still apply.
    // A <meta http-equiv="refresh"> would navigate it to a file:// URL all the same, and the app's page carries none.
    if (lower(req.body).find("http-equiv") != std::string::npos) return text(res, 400, "error: the page carries an http-equiv tag (a refresh would print another file)\n");
    const std::string csp = "<!doctype html><meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; style-src 'unsafe-inline'; img-src data:; font-src data:\">";
    if (!write_file(page, csp + req.body)) return text(res, 500, "error: cannot write " + page.u8string() + "\n");
    const std::string url = file_url(page.u8string());   // ASCII: every other byte is percent-encoded
    std::string err;
    const Proc p = spawn(S.browser, {"--headless", "--no-first-run", "--no-default-browser-check", "--no-pdf-header-footer", "--virtual-time-budget=10000",
                                     "--user-data-dir=" + (S.dir / "pdf-profile").u8string(), "--print-to-pdf=" + tmp.u8string(), url}, err);
    if (!p) return text(res, 500, "error: " + err + "\n");
    const int code = finish(p, 30000);
    const std::string pdf = read_file(tmp);
    if (code != 0 || pdf.rfind("%PDF-", 0) != 0)
      return text(res, 500, "error: the browser printed no PDF (" + (code == -1 ? "no PDF within 30 s" : "exit code " + std::to_string(code)) + "): " +
                                S.browser.u8string() + "\n");
    if (fs::rename(tmp, out, fe); fe) return text(res, 409, "error: " + out.u8string() + " is open in another program: close the PDF and generate again\n");
    std::string fonts, fallback;
    for (const std::string& f : pdf_fonts(pdf)) {
      fonts += (fonts.empty() ? "" : ", ") + json_str(f);
      if (!kit_font(f)) fallback += (fallback.empty() ? "" : ", ") + json_str(f);
    }
    json(res, 200, "{\"pdf\": " + json_str(out.u8string()) + ", \"url\": " + json_str("http://" + req.get_header_value("Host") + "/reports/" + id + "/pdf") +
                       ", \"pages\": " + std::to_string(pdf_pages(pdf)) + ", \"bytes\": " + std::to_string(pdf.size()) + ", \"fonts\": [" + fonts +
                       "], \"fallback\": [" + fallback + "]}");
  });
  svr.Get(R"(/reports/([a-z0-9-]{1,64})/pdf)", [&](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1];
    std::string pdf = read_file(reports / id / "report.pdf");   // read whole: no handle stays open for the next print's rename
    if (pdf.empty()) return text(res, 404, "error: no PDF of this report yet: generate it (POST /reports/{id}/pdf)\n");
    res.set_header("Content-Disposition", "inline; filename=\"" + id + ".pdf\"");
    res.set_header("Cache-Control", "no-store");
    res.set_content(std::move(pdf), "application/pdf");
  });
  // The hidden instance's record (its settings and the steps it took), in memory, for the app to pick up when it opens.
  svr.Get("/session", [&](const httplib::Request&, httplib::Response& res) {
    std::lock_guard<std::mutex> lock(S.mcpMu);
    if (S.session.empty()) { res.status = 204; return; }   // the usual answer to every app load: no console error
    json(res, 200, S.session);
  });
  svr.Put("/session", [&](const httplib::Request& req, httplib::Response& res) {
    if (!is_object(req.body)) return text(res, 400, "error: the body is one JSON object\n");
    std::lock_guard<std::mutex> lock(S.mcpMu);
    S.session = req.body;
    res.status = 204;
  });
  svr.Delete("/session", [&](const httplib::Request&, httplib::Response& res) {   // picked up: the hidden instance ends too
    std::lock_guard<std::mutex> lock(S.mcpMu);
    S.session.clear();
    stop_hidden(S);
    res.status = 204;
  });

  std::thread(worker, std::ref(S)).detach();   // lives as long as the process
  std::fprintf(stderr, "daylight_server: http://localhost:%d  docs /docs  gpu %s  cache %s%s%s\n", port, S.gpu.c_str(), S.dir.u8string().c_str(),
               web.empty() ? "" : ("  web " + web).c_str(), mcp ? "  mcp /mcp" : "");
  try {
    if (!svr.listen("0.0.0.0", port)) { std::fprintf(stderr, "error: cannot listen on port %d\n", port); return 2; }
  } catch (const std::exception& e) {   // the accept loop's own allocations are not inside any handler
    std::fprintf(stderr, "error: the server stopped: %s\n", e.what());
    return 2;
  }
  return 0;
}
