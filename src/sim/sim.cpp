#include "sim/sim.h"

#include <windows.h>

#include <cstdio>
#include <string>

#include "core/json.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"
#include "gestures/gestures.h"
#include "input/buttons.h"
#include "sim/sim_script.h"

namespace scctvr::camera {
bool ScreenContext();
uintptr_t LastController();
}

namespace scctvr::sim {
namespace {

Script g_script;
bool g_running = false;
std::string g_lastScriptSetting = "off";
LARGE_INTEGER g_start{}, g_freq{};
size_t g_nextStep = 0;
Probes g_mark;
int g_passed = 0, g_failed = 0;
std::string g_report;

xr::HeadPose g_head;
xr::HandPoses g_hands[2];
input::HandControls g_controls[2];

int g_offPawn = -1, g_offLocation = -1, g_offRotation = -1, g_offEyeHeight = -1;

xr::HeadPose ToXr(const Pose& p) {
  xr::HeadPose h;
  h.valid = true;
  h.orientation = p.orientation;
  h.position = p.position;
  return h;
}

void Apply(const State& s) {
  g_head = ToXr(s.head);
  for (int k = 0; k < 2; ++k) {
    g_hands[k].grip = ToXr(s.hand[k]);
    g_hands[k].aim = ToXr(s.hand[k]);  // The script's hand pose is also its pointing ray.
    g_controls[k] = s.controls[k];
  }
}

Probes Sample() {
  Probes p;
  if (g_offPawn < 0) {
    g_offPawn = ue::OffsetOf("Controller", "Pawn");
    g_offLocation = ue::OffsetOf("Actor", "Location");
    g_offRotation = ue::OffsetOf("Actor", "Rotation");
    g_offEyeHeight = ue::OffsetOf("Pawn", "EyeHeight");
  }
  p.screen = camera::ScreenContext();
  p.buttonsDown = buttons::Held();
  p.gogglesDown = gestures::GogglesDown();
  const uintptr_t controller = camera::LastController();
  if (!controller || g_offPawn < 0 || g_offLocation < 0 || g_offRotation < 0) return p;
  const uintptr_t pawn = ue::Read<uintptr_t>(controller + g_offPawn);
  if (!pawn) return p;
  p.x = ue::Read<float>(pawn + g_offLocation);
  p.y = ue::Read<float>(pawn + g_offLocation + 4);
  p.yawDeg = ue::Read<int32_t>(controller + g_offRotation + 4) * 360.0 / 65536.0;
  if (g_offEyeHeight >= 0) p.eyeHeight = ue::Read<float>(pawn + g_offEyeHeight);
  p.valid = true;
  return p;
}

void Report(const char* line) {
  LOG_I("sim", "%s", line);
  g_report += line;
  g_report += "\n";
}

void Start(const std::string& name) {
  const std::wstring path = mod::DataDir() + L"\\sim\\" + std::wstring(name.begin(), name.end()) + L".json";
  json::Value doc;
  std::string err;
  g_script = Script{};
  if (!json::ParseFile(path, doc, err) || !g_script.Load(doc, err)) {
    LOG_E("sim", "script '%s': %s", name.c_str(), err.c_str());
    return;
  }
  QueryPerformanceFrequency(&g_freq);
  QueryPerformanceCounter(&g_start);
  g_running = true;
  g_nextStep = 0;
  g_passed = g_failed = 0;
  g_report.clear();
  xr::RequestRecenter();  // Every run starts from the same tracking origin (roomscale drags it).
  g_mark = Sample();
  char line[200];
  snprintf(line, sizeof(line), "run '%s' started: %zu steps, %.1f s", name.c_str(), g_script.Steps().size(), g_script.Duration());
  Report(line);
}

void Finish() {
  g_running = false;
  char line[200];
  snprintf(line, sizeof(line), "run '%s' finished: %d passed, %d failed -> %s", g_script.Name().c_str(), g_passed, g_failed,
           g_failed ? "FAIL" : "PASS");
  Report(line);
  Apply(State{});  // Back to neutral: nothing held.
  const std::wstring path = mod::DataDir() + L"\\sim\\" + std::wstring(g_lastScriptSetting.begin(), g_lastScriptSetting.end()) + L".result.txt";
  if (FILE* f = _wfopen(path.c_str(), L"wb")) {
    fwrite(g_report.data(), 1, g_report.size(), f);
    fclose(f);
  }
}

}  // namespace

bool Active() { return mod::Cfg()->GetBool("sim.enabled", false); }

void Update() {
  if (!Active()) {
    g_running = false;
    return;
  }
  const std::string want = mod::Cfg()->GetEnum("sim.script", "off");
  if (want != g_lastScriptSetting) {
    g_lastScriptSetting = want;
    if (want != "off") Start(want);
    else g_running = false;
  }
  if (!g_running) {
    if (!g_head.valid) Apply(State{});  // Neutral pose while idle.
    return;
  }
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const double t = double(now.QuadPart - g_start.QuadPart) / g_freq.QuadPart;
  Apply(g_script.At(t));
  const auto& steps = g_script.Steps();
  while (g_nextStep < steps.size() && steps[g_nextStep].t <= t) {
    const Step& s = steps[g_nextStep++];
    const Probes p = Sample();
    char line[300];
    for (const Check& c : s.checks) {
      std::string detail;
      const bool ok = Evaluate(c, g_mark, p, detail);
      (ok ? g_passed : g_failed)++;
      snprintf(line, sizeof(line), "  t=%5.2f %s %s (%s)%s%s", s.t, ok ? "PASS" : "FAIL", c.key.c_str(), detail.c_str(),
               s.note.empty() ? "" : " - ", s.note.c_str());
      Report(line);
    }
    if (s.mark) g_mark = p;
  }
  if (g_nextStep >= steps.size()) Finish();
}

const xr::HeadPose& Head() { return g_head; }
const xr::HandPoses& Hand(int hand) { return g_hands[hand == input::kLeft ? 0 : 1]; }
void Controls(input::HandControls out[2]) {
  out[0] = g_controls[0];
  out[1] = g_controls[1];
}

}  // namespace scctvr::sim
