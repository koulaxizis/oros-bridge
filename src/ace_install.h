#pragma once
#include <string>
#include <nlohmann/json.hpp>

namespace ob {
namespace aceinstall {

// The ACE-Step installer (0.16.0, DESIGN decision 25): orOS Studio's
// «Sound with AI» asks for it; nothing installs on its own. Bridge downloads
// uv (one program, from PyPI, checked by its SHA-256) and runs the built-in
// res/ace_install.py with uv's own Python 3.12: ACE-Step's code at the
// reviewed commit, the Python packages of ACE-Step's uv.lock, the models at
// fixed revisions, every file checked against res/ace_manifest.json; last of
// all approved-hashes.txt (the worker's gate) and installed.json. Below the
// recommended hardware it warns and still allows (Chris 2026-12-07).

// What this computer has and what the install needs:
// {platform, supported, ramGB, diskFreeGB, gpu {name, vramGB} | null,
//  apple, speed "gpu"|"apple"|"cpu", warnings ["ram","disk"],
//  needs {diskGB, ramGB, vramGB, appleGB}, downloadGB,
//  ace {commit}, models [repo…], installed, install {state, step, pct, error, code}}
nlohmann::json check();
// The install's state: {state "idle"|"running"|"done"|"failed"|"cancelled", step, pct, done, total, code, error}
nlohmann::json state();
// Starts the install on its own thread; events go to every page that
// listens to ACE (aceInstallProgress {step, pct, done, total},
// aceInstallDone, aceInstallError {code, error}). err: unsupported, busy.
bool start(std::string& err);
// Stops a running install (its downloads stay for the next try).
bool cancel(std::string& err);
// Removes what the installer put in the ACE folder (never other files).
// err: busy, files.
bool uninstall(std::string& err);
// The bridge quits: a running install is stopped.
void shutdown();

}  // namespace aceinstall
}  // namespace ob
