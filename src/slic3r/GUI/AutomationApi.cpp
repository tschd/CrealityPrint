#include "HttpServer.hpp"
#include "AutomationApi.hpp"

#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "Tab.hpp"
#include "GUI.hpp"
#include "BackgroundSlicingProcess.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r_version.h"
#include "libslic3r/miniz_extension.hpp"
#include "libslic3r/Format/objparser.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <stdexcept>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <wx/dialog.h>
#include <wx/timer.h>
#include <wx/utils.h>
#include <wx/window.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Slic3r { namespace GUI {

namespace {

using json = nlohmann::json;

const char* const ROUTE_PREFIX = "/automation/v1/";

std::atomic<bool> s_enabled{false};
// GUI thread only. Set while an action runs: load_files runs the event loop
// in its progress dialog, so a second action could start inside the first.
bool s_in_action = false;

struct GuiResult
{
    int         status{500};
    std::string body;
};
using GuiFn = std::function<GuiResult()>;

void refresh_snapshot();  // GUI thread; below

std::string dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

GuiResult ok(const json& j) { return {200, dump(j)}; }
GuiResult fail(int status, const std::string& code, const std::string& message)
{
    return {status, AutomationApi::error_json(code, message)};
}

// Lifetime rule: only handlers inside the io_service hold a shared_ptr to a
// Pending (the timer wait handler and the posted result). The GUI function
// holds a weak_ptr. A CallAfter function that is still queued at exit is
// destroyed after the io_service; it must not own a session or a timer.
struct Pending
{
    Pending(boost::asio::io_service& io, AutomationReply r) : timer(io), reply(std::move(r)) {}
    boost::asio::deadline_timer timer;
    AutomationReply             reply;
    bool                        done{false};

    // http_server thread only
    void finish(int status, const std::string& body)
    {
        if (done)
            return;
        done = true;
        boost::system::error_code ignored;
        timer.cancel(ignored);
        AutomationReply r = std::move(reply);
        reply             = nullptr;
        if (r)
            r(status, body);
    }
};

// http_server thread. Runs fn on the GUI thread and replies with its result,
// or with 504 after 30 s. exclusive: refuse while another action runs.
void run_on_gui(boost::asio::io_service& io, AutomationReply reply, GuiFn fn, bool exclusive)
{
    auto pending = std::make_shared<Pending>(io, std::move(reply));
    pending->timer.expires_from_now(boost::posix_time::seconds(30));
    pending->timer.async_wait([pending](const boost::system::error_code& ec) {
        if (!ec)
            pending->finish(504, AutomationApi::error_json("unresponsive",
                "The window did not answer in 30 s. The action can still run later."));
    });

    std::weak_ptr<Pending> weak = pending;
    wxGetApp().CallAfter([weak, fn, exclusive]() {
        if (wxGetApp().is_closing())
            return;
        GuiResult result;
        if (exclusive && s_in_action) {
            result = fail(409, "busy", "Another automation action runs.");
        } else {
            if (exclusive)
                s_in_action = true;
            try {
                result = fn();
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << "automation: action failed: " << e.what();
                result = fail(500, "internal", "The action failed. See the log of the app.");
            } catch (...) {
                BOOST_LOG_TRIVIAL(error) << "automation: action failed with an unknown exception";
                result = fail(500, "internal", "The action failed. See the log of the app.");
            }
            if (exclusive) {
                s_in_action = false;
                refresh_snapshot();
            }
        }
        // GUI thread: HttpServer::stop() runs on this thread too.
        wxGetApp().get_server()->post([weak, result]() {
            if (auto p = weak.lock())
                p->finish(result.status, result.body);
        });
    });
}

// The job root: %LOCALAPPDATA%\creality-mcp\jobs. Empty when it is not known.
boost::filesystem::path job_root()
{
    wxString base;
    if (!wxGetEnv("LOCALAPPDATA", &base) || base.empty())
        return boost::filesystem::path();
    return boost::filesystem::path(base.ToStdWstring()) / "creality-mcp" / "jobs";
}

bool is_link(const boost::filesystem::path& p)
{
#ifdef _WIN32
    const DWORD attributes = ::GetFileAttributesW(p.wstring().c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return true;
#endif
    boost::system::error_code ec;
    return boost::filesystem::is_symlink(boost::filesystem::symlink_status(p, ec));
}

// Accepts only a path inside the job root (spec, Endpoints, "Paths"): no
// UNC or device path, no "..", no junction or symlink below the root, and
// the canonical path stays inside the root (compare without case).
// raw is UTF-8. Returns false and sets why when the path is refused.
bool path_in_job_root(const std::string& raw, boost::filesystem::path& out, std::string& why)
{
    namespace fs = boost::filesystem;
    if (raw.empty() || raw.find('\0') != std::string::npos) {
        why = "The path is empty.";
        return false;
    }
    // No file-system call before the lexical checks: a UNC path would make
    // Windows contact the named server.
    std::string normal = raw;
    std::replace(normal.begin(), normal.end(), '/', '\\');
    if (normal.size() < 4 || normal.compare(0, 2, "\\\\") == 0) {
        why = "UNC and device paths are refused.";
        return false;
    }
    const bool drive_letter = ((normal[0] >= 'A' && normal[0] <= 'Z') || (normal[0] >= 'a' && normal[0] <= 'z')) &&
                              normal[1] == ':' && normal[2] == '\\';
    if (!drive_letter || normal.find(':', 2) != std::string::npos) {
        why = "The path must start with a drive letter, with no other colon.";
        return false;
    }
    const fs::path given(boost::nowide::widen(normal));
    for (const fs::path& part : given) {
        if (part == ".." || part == ".") {
            why = "A path with . or .. is refused.";
            return false;
        }
    }
    const fs::path root = job_root();
    if (root.empty()) {
        why = "The job root is not known.";
        return false;
    }
    // Lexical: the given path has the job root as its first parts (no case).
    {
        auto root_it  = root.begin();
        auto given_it = given.begin();
        for (; root_it != root.end(); ++root_it, ++given_it) {
            if (given_it == given.end() || !boost::algorithm::iequals(root_it->wstring(), given_it->wstring())) {
                why = "The path is outside the job root.";
                return false;
            }
        }
        if (given_it == given.end()) {
            why = "The path is the job root itself.";
            return false;
        }
    }
    boost::system::error_code ec;
    if (!fs::is_directory(root, ec)) {
        why = "The job root does not exist.";
        return false;
    }
    // The walk on the path as given, before weakly_canonical: it follows a link,
    // and a link to a UNC target makes Windows contact that server.
    {
        fs::path below = root;
        auto     given_it = given.begin();
        for (auto it = root.begin(); it != root.end() && given_it != given.end(); ++it)
            ++given_it;
        for (; given_it != given.end(); ++given_it) {
            below /= *given_it;
            if (is_link(below)) {
                why = "A junction or a symlink in the path is refused.";
                return false;
            }
        }
    }
    const fs::path canonical_root = fs::weakly_canonical(root, ec);
    if (ec) {
        why = "The job root cannot be resolved.";
        return false;
    }
    const fs::path canonical = fs::weakly_canonical(given, ec);
    if (ec) {
        why = "The path cannot be resolved.";
        return false;
    }
    auto       root_it = canonical_root.begin();
    auto       path_it = canonical.begin();
    fs::path   walked;
    for (; root_it != canonical_root.end(); ++root_it, ++path_it) {
        if (path_it == canonical.end() || !boost::algorithm::iequals(root_it->wstring(), path_it->wstring())) {
            why = "The path is outside the job root.";
            return false;
        }
        walked /= *path_it;
    }
    if (path_it == canonical.end()) {
        why = "The path is the job root itself.";
        return false;
    }
    // No link in the part below the root.
    for (; path_it != canonical.end(); ++path_it) {
        walked /= *path_it;
        if (is_link(walked)) {
            why = "A junction or a symlink in the path is refused.";
            return false;
        }
    }
    out = canonical;
    return true;
}

// http_server thread. Guards that hold before the token check: a web page in
// a browser on this machine can reach the loopback port.
// Returns false after it sent the reply.
bool request_allowed(const AutomationRequest& request, const AutomationReply& reply)
{
    // A browser sends Origin on each cross-origin POST.
    if (request.headers.count("origin") != 0) {
        reply(403, AutomationApi::error_json("forbidden", "A request with an Origin header is refused."));
        return false;
    }
    // DNS rebinding: the Host of a rebound name is not the loopback name.
    const auto host_it = request.headers.find("host");
    std::string host   = host_it == request.headers.end() ? std::string() : host_it->second;
    host               = host.substr(0, host.find(':'));
    if (host != "127.0.0.1" && host != "localhost") {
        reply(403, AutomationApi::error_json("forbidden", "The Host header must be 127.0.0.1 or localhost."));
        return false;
    }
    // A cross-origin page cannot send this content type without a preflight.
    if (request.method == "POST") {
        const auto type_it = request.headers.find("content-type");
        if (type_it == request.headers.end() || !boost::algorithm::istarts_with(type_it->second, "application/json")) {
            reply(400, AutomationApi::error_json("bad_request", "A POST needs content-type application/json."));
            return false;
        }
    }
    if (request.method != "GET" && request.method != "POST") {
        reply(404, AutomationApi::error_json("not_found", "No such route."));
        return false;
    }
    return true;
}

// GUI thread only. The scan of GUI_App.cpp (ShowUpdateReady).
bool modal_open()
{
    for (wxWindow* w : wxTopLevelWindows) {
        if (w == wxGetApp().mainframe)
            continue;
        if (auto* dlg = dynamic_cast<wxDialog*>(w)) {
            if (dlg->IsModal() && dlg->IsShown())
                return true;
        }
    }
    return false;
}

// GUI thread only.
json plates_json()
{
    json           plates = json::array();
    Plater*        plater = wxGetApp().plater();
    PartPlateList& list   = plater->get_partplate_list();
    for (int i = 0; i < list.get_plate_count(); ++i) {
        PartPlate* plate = list.get_plate(i);
        if (plate == nullptr)
            continue;
        json objects = json::array();
        for (ModelObject* object : plate->get_objects_on_this_plate()) {
            if (object != nullptr)
                objects.push_back(object->name);
        }
        plates.push_back({{"index", i}, {"name", plate->get_plate_name()}, {"objects", objects},
                          {"sliced", plate->is_slice_result_valid()}});
    }
    return {{"plates", plates}, {"current_plate", list.get_curr_plate_index()}};
}

// GUI thread only.
json selected_presets_json()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    return {{"printer", bundle->printers.get_selected_preset_name()},
            {"process", bundle->prints.get_selected_preset_name()},
            {"filaments", bundle->filament_presets}};
}

// ---- session: token and session file (spec, Fork changes 5; Auth) ---------

std::string s_token;                     // set before s_enabled, then read-only
std::string s_session_file;              // UTF-8; GUI thread only

std::string make_token()
{
    // MSVC backs std::random_device with the system CSPRNG (RtlGenRandom).
    std::random_device rd;
    static const char* hex = "0123456789abcdef";
    std::string        out;
    out.reserve(64);
    for (int i = 0; i < 32; ++i) {
        const unsigned v = rd() & 0xffu;
        out.push_back(hex[v >> 4]);
        out.push_back(hex[v & 0xfu]);
    }
    return out;
}

// file is UTF-8 (data_dir() is UTF-8).
bool write_session_file(const std::string& file, const json& content)
{
    namespace fs = boost::filesystem;
    const std::string tmp = file + ".tmp";
    {
        boost::nowide::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        out << dump(content);
        if (!out)
            return false;
    }
    boost::system::error_code ec;
    fs::rename(fs::path(boost::nowide::widen(tmp)), fs::path(boost::nowide::widen(file)), ec);
    if (ec) {
        fs::remove(fs::path(boost::nowide::widen(tmp)), ec);
        return false;
    }
    return true;
}

// Compares in a time that does not depend on where the strings differ.
bool same_secret(const std::string& a, const std::string& b)
{
    const size_t n    = std::max(a.size(), b.size());
    unsigned     diff = static_cast<unsigned>(a.size() ^ b.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned char x = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char y = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned>(x ^ y);
    }
    return diff == 0 && !a.empty();
}

// http_server thread. Returns false after it sent the reply.
bool authorized(const AutomationRequest& request, const AutomationReply& reply)
{
    const auto it = request.headers.find("authorization");
    const std::string given = it == request.headers.end() ? std::string() : it->second;
    if (!same_secret(given, "Bearer " + s_token)) {
        reply(401, AutomationApi::error_json("unauthorized", "The bearer token is missing or wrong."));
        return false;
    }
    return true;
}

// ---- status snapshot (spec, Fork changes 3) --------------------------------

double now_s()
{
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// A slice or an export: idle, running, done, failed.
struct JobState
{
    std::string state{"idle"};
    std::string message;
    double      started{0};
    int         percent{0};
    int         plate{-1};
    std::string path;
    json        result = json::object();

    json to_json() const
    {
        json j = {{"state", state}, {"message", message}, {"percent", percent}, {"plate", plate}};
        if (started > 0)
            j["started"] = started;
        if (!path.empty())
            j["path"] = path;
        if (state == "done")
            j["result"] = result;
        return j;
    }
    void start(int plate_index, const std::string& path_utf8)
    {
        state   = "running";
        message = std::string();
        started = now_s();
        percent = 0;
        plate   = plate_index;
        path    = path_utf8;
        result  = json::object();
    }
    void fail(const std::string& why)
    {
        state   = "failed";
        message = why;
    }
};

struct Snapshot
{
    bool        ready{false};
    std::string project;
    bool        dirty{false};
    bool        modal{false};
    bool        slicing{false};
    json        presets = json::object();
    json        plates  = json::object();
    JobState    slice;
    JobState    exported;
    std::string override_error;  // the last deferred override apply that failed
};

std::mutex s_snapshot_mutex;
Snapshot   s_snapshot;  // under s_snapshot_mutex; only the GUI thread writes it

const double SLICE_TIMEOUT_S  = 1800;
const double EXPORT_TIMEOUT_S = 120;

// GUI thread only. Stats of a finished slice of a plate.
json slice_stats(int plate_index)
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return json::object();
    PartPlate* plate = plater->get_partplate_list().get_plate(plate_index);
    json       out   = json::object();
    if (plate == nullptr)
        return out;
    if (GCodeProcessorResult* result = plate->get_slice_result()) {
        out["moves"]  = result->moves.size();
        out["time_s"] = result->print_statistics.modes[0].time;
    }
    out["ready_for_export"] = plate->is_slice_result_ready_for_export();
    return out;
}

// GUI thread only. Fills the snapshot; skips the walk of the model while an
// action runs (the model can be half loaded).
void refresh_snapshot()
{
    if (wxGetApp().is_closing())
        return;
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    const bool  modal   = modal_open();
    const bool  slicing = plater->is_background_process_slicing();
    const bool  dirty   = plater->is_project_dirty();
    std::string project = into_u8(plater->get_project_name());
    json        presets, plates;
    const bool  walk = !s_in_action;
    if (walk) {
        presets = selected_presets_json();
        plates  = plates_json();
    }

    std::lock_guard<std::mutex> lock(s_snapshot_mutex);
    s_snapshot.ready   = true;
    s_snapshot.modal   = modal;
    s_snapshot.slicing = slicing;
    s_snapshot.dirty   = dirty;
    s_snapshot.project = project;
    if (walk) {
        s_snapshot.presets = presets;
        s_snapshot.plates  = plates;
    }
    const double now = now_s();
    JobState&    sl  = s_snapshot.slice;
    if (sl.state == "running") {
        // A reslice of a valid result sends no event: the plate state decides.
        PartPlate* plate = plater->get_partplate_list().get_plate(sl.plate);
        if (!slicing && now - sl.started > 1.0 && plate != nullptr && plate->is_slice_result_valid()) {
            sl.state   = "done";
            sl.percent = 100;
            sl.result  = slice_stats(sl.plate);
        } else if (now - sl.started > SLICE_TIMEOUT_S) {
            sl.fail("slice_timeout");
        }
    }
    JobState& ex = s_snapshot.exported;
    if (ex.state == "running" && now - ex.started > EXPORT_TIMEOUT_S)
        ex.fail("export_timeout");
}

json snapshot_status()
{
    std::lock_guard<std::mutex> lock(s_snapshot_mutex);
    const Snapshot& s    = s_snapshot;
    std::string     busy = "idle";
    if (s.modal)
        busy = "modal";
    else if (s.slicing || s.slice.state == "running")
        busy = "slicing";
    else if (s.exported.state == "running")
        busy = "exporting";
    return {{"app_version", CREALITYPRINT_VERSION}, {"ready", s.ready}, {"project", s.project},
            {"dirty", s.dirty}, {"busy", busy}, {"presets", s.presets}, {"plates", s.plates},
            {"slice", s.slice.to_json()}, {"export", s.exported.to_json()},
            {"override_error", s.override_error}};
}

// GUI thread only. A model, preset or override change makes the old slice and
// export results stale: a poll must not report them as the result of the new state.
void reset_jobs()
{
    std::lock_guard<std::mutex> lock(s_snapshot_mutex);
    if (s_snapshot.slice.state != "running")
        s_snapshot.slice = JobState();
    if (s_snapshot.exported.state != "running")
        s_snapshot.exported = JobState();
}

// ---- plater events ---------------------------------------------------------
// The plater binds its own handlers on the same object, and a later Bind runs
// first: each handler here calls Skip() first and works in a CallAfter.

void on_slicing_update(Slic3r::SlicingStatusEvent& evt)
{
    evt.Skip();
    const int         percent = evt.status.percent;
    const std::string text    = evt.status.text;
    if (percent < 0)
        return;
    std::lock_guard<std::mutex> lock(s_snapshot_mutex);
    if (s_snapshot.slice.state == "running") {
        s_snapshot.slice.percent = percent;
        s_snapshot.slice.message = text;
    }
}

void on_process_completed(Slic3r::SlicingProcessCompletedEvent& evt)
{
    evt.Skip();
    const bool  finished  = evt.finished();
    const bool  cancelled = evt.cancelled();
    std::string message;
    if (evt.error()) {
        try {
            message = evt.format_error_message().first;
        } catch (...) {
            message = "The slice failed.";
        }
    }
    wxGetApp().CallAfter([finished, cancelled, message]() {
        if (wxGetApp().is_closing())
            return;
        try {
        int plate = -1;
        {
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            plate = s_snapshot.slice.plate;
        }
        const json stats = finished ? slice_stats(plate) : json::object();
        // A printer that is not a Bambu printer exports in finalize_gcode(), which
        // sends no EVT_EXPORT_FINISHED (BackgroundSlicingProcess.cpp:342): the end of
        // the process is the end of the export.
        std::string export_path;
        {
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            if (s_snapshot.exported.state == "running")
                export_path = s_snapshot.exported.path;
        }
        boost::system::error_code ec;
        unsigned long long        export_size = 0;
        bool                      export_file = false;
        if (finished && !export_path.empty()) {
            const boost::filesystem::path file(boost::nowide::widen(export_path));
            export_file = boost::filesystem::is_regular_file(file, ec);
            if (export_file)
                export_size = boost::filesystem::file_size(file, ec);
        }
        {
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            JobState& ex = s_snapshot.exported;
            if (ex.state == "running" && !finished)
                ex.fail(cancelled ? "cancelled" : message);
            else if (ex.state == "running" && finished) {
                if (export_file) {
                    ex.state   = "done";
                    ex.percent = 100;
                    ex.result  = {{"path", ex.path}, {"size", ec ? 0ULL : export_size}};
                } else {
                    ex.fail("The export ended, but the file does not exist.");
                }
            }
            JobState& sl = s_snapshot.slice;
            if (sl.state == "running") {
                if (finished) {
                    sl.state   = "done";
                    sl.percent = 100;
                    sl.result  = stats;
                } else {
                    sl.fail(cancelled ? "cancelled" : message);
                }
            }
        }
        refresh_snapshot();
        } catch (const std::exception& e) {
            // An exception must not reach the wx event loop.
            BOOST_LOG_TRIVIAL(error) << "automation: process completed handler failed: " << e.what();
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            if (s_snapshot.slice.state == "running")
                s_snapshot.slice.fail("internal");
            if (s_snapshot.exported.state == "running")
                s_snapshot.exported.fail("internal");
        } catch (...) {
            BOOST_LOG_TRIVIAL(error) << "automation: process completed handler failed";
        }
    });
}

// Two UTF-8 paths name the same file: no case, '/' and '\' alike.
bool same_file_name(std::string a, std::string b)
{
    std::replace(a.begin(), a.end(), '/', '\\');
    std::replace(b.begin(), b.end(), '/', '\\');
    return boost::algorithm::iequals(boost::nowide::widen(a), boost::nowide::widen(b));
}

void on_export_finished(wxCommandEvent& evt)
{
    evt.Skip();
    const std::string path = into_u8(evt.GetString());
    wxGetApp().CallAfter([path]() {
        if (wxGetApp().is_closing())
            return;
        boost::system::error_code ec;
        const auto size = boost::filesystem::file_size(boost::filesystem::path(boost::nowide::widen(path)), ec);
        {
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            JobState& ex = s_snapshot.exported;
            const bool same = same_file_name(path, ex.path);
            if (ex.state == "running" && same) {
                ex.state   = "done";
                ex.percent = 100;
                ex.result  = {{"path", path}, {"size", ec ? 0 : static_cast<unsigned long long>(size)}};
            }
        }
        refresh_snapshot();
    });
}

wxTimer* s_timer        = nullptr;  // GUI thread only
Plater*  s_bound_plater = nullptr;  // GUI thread only

void on_timer(wxTimerEvent&) { refresh_snapshot(); }

// ---- action routes (spec, Endpoints) ---------------------------------------

// GUI thread. The common guard of each POST, after the in-action flag.
bool post_blocked(GuiResult& out)
{
    if (modal_open()) {
        out = fail(409, "modal", "A dialog is open in the window. TS closes it first.");
        return true;
    }
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr) {
        out = fail(409, "busy", "The window is not ready.");
        return true;
    }
    bool exporting = false;
    {
        std::lock_guard<std::mutex> lock(s_snapshot_mutex);
        exporting = s_snapshot.exported.state == "running";
    }
    if (plater->is_background_process_slicing() || exporting) {
        out = fail(409, "busy", "A slice or an export runs.");
        return true;
    }
    return false;
}

// Refuses a 3MF whose project config has a post_process script: the export
// of the window runs it (spike 2026-11-30). Returns false and sets why.
bool project_3mf_safe(const boost::filesystem::path& file, std::string& why)
{
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!open_zip_reader(&zip, boost::nowide::narrow(file.wstring()))) {
        why = "The 3MF cannot be opened.";
        return false;
    }
    bool       safe  = true;
    const int  index = mz_zip_reader_locate_file(&zip, "Metadata/project_settings.config", nullptr, 0);
    if (index >= 0) {
        size_t size = 0;
        void*  data = mz_zip_reader_extract_to_heap(&zip, static_cast<mz_uint>(index), &size, 0);
        if (data == nullptr) {
            why  = "The project settings of the 3MF cannot be read.";
            safe = false;
        } else {
            const json config = json::parse(std::string(static_cast<const char*>(data), size), nullptr, false);
            mz_free(data);
            if (config.is_discarded() || !config.is_object()) {
                why  = "The project settings of the 3MF are not JSON.";
                safe = false;
            } else if (config.contains("post_process")) {
                const json& pp = config["post_process"];
                bool        has_script = false;
                if (pp.is_string())
                    has_script = !pp.get<std::string>().empty();
                else if (pp.is_array())
                    for (const json& line : pp)
                        has_script = has_script || (line.is_string() && !line.get<std::string>().empty());
                if (has_script) {
                    why  = "The 3MF has a post_process script. Remove it before the load.";
                    safe = false;
                }
            }
        }
    }
    close_zip_reader(&zip);
    return safe;
}

// GUI thread. True when the active config has a post_process script. The file
// check of a 3MF can miss a script (another entry name, an embedded preset), so
// slice and export check the config that the window really uses.
bool active_post_process()
{
    const DynamicPrintConfig config = wxGetApp().preset_bundle->full_config();
    if (const auto* pp = config.option<ConfigOptionStrings>("post_process"))
        for (const std::string& line : pp->values)
            if (!boost::algorithm::trim_copy(line).empty())
                return true;
    return false;
}

// A name an OBJ or MTL file gives to another file. load_obj() calls exists() on
// each mtllib name (OBJ.cpp:61) and each map_Kd name (OBJ.cpp:352-356): a UNC name
// makes Windows contact that server. Only a plain relative name is safe.
bool plain_relative_name(const std::string& name)
{
    if (name.empty())
        return true;
    return name[0] != '/' && name[0] != '\\' && name.find(':') == std::string::npos &&
           name.find("..") == std::string::npos;
}

// Checks the values the loader itself parses (ObjParser), so a line ending or
// whitespace trick cannot make the check and the loader read different names.
bool obj_safe(const boost::filesystem::path& file, std::string& why)
{
    const std::string     file_utf8 = boost::nowide::narrow(file.wstring());
    ObjParser::ObjData    data;
    if (!ObjParser::objparse(file_utf8.c_str(), data)) {
        why = "The OBJ file cannot be read.";
        return false;
    }
    for (const std::string& mtl : data.mtllibs) {
        if (!plain_relative_name(mtl)) {
            why = "The OBJ file names a material file outside its folder (mtllib " + mtl + ").";
            return false;
        }
        if (mtl.empty())
            continue;
        // The loader tries the name against its working folder first (OBJ.cpp:61):
        // a hit there is a file outside the job root.
        boost::system::error_code ec;
        if (boost::filesystem::exists(boost::filesystem::path(boost::nowide::widen(mtl)), ec)) {
            why = "The material file name " + mtl + " also names a file in the app's folder.";
            return false;
        }
        // Then against the OBJ's folder: the same checks as a model path (no link).
        boost::filesystem::path mtl_path;
        if (!path_in_job_root(boost::nowide::narrow((file.parent_path() / boost::nowide::widen(mtl)).wstring()), mtl_path, why))
            return false;
        if (!boost::filesystem::is_regular_file(mtl_path, ec))
            continue;  // the loader skips a missing material file
        ObjParser::MtlData mtl_data;
        if (!ObjParser::mtlparse(boost::nowide::narrow(mtl_path.wstring()).c_str(), mtl_data))
            continue;
        for (const auto& entry : mtl_data.new_mtl_unmap) {
            if (!entry.second || entry.second->map_Kd.empty())
                continue;
            const std::string& texture = entry.second->map_Kd;
            if (!plain_relative_name(texture)) {
                why = "The material file names a texture outside its folder (map_Kd " + texture + ").";
                return false;
            }
            // The loader joins a texture name to the OBJ's folder (OBJ.cpp:352-354).
            boost::filesystem::path texture_path;
            if (!path_in_job_root(boost::nowide::narrow((file.parent_path() / boost::nowide::widen(texture)).wstring()),
                                  texture_path, why))
                return false;
        }
    }
    return true;
}

bool model_extension(const boost::filesystem::path& path)
{
    static const std::set<std::string> allowed = {".stl", ".obj", ".3mf", ".step", ".stp"};
    return allowed.count(boost::algorithm::to_lower_copy(path.extension().string())) != 0;
}

GuiResult action_models(const std::vector<std::string>& paths, bool new_project)
{
    GuiResult blocked;
    if (post_blocked(blocked))
        return blocked;
    std::vector<boost::filesystem::path> checked;
    for (const std::string& raw : paths) {
        boost::filesystem::path path;
        std::string             why;
        if (!path_in_job_root(raw, path, why))
            return fail(400, "bad_path", why);
        boost::system::error_code ec;
        if (!boost::filesystem::is_regular_file(path, ec))
            return fail(400, "bad_path", "The file does not exist.");
        if (!model_extension(path))
            return fail(400, "bad_path", "The file type must be .stl, .obj, .3mf, .step or .stp.");
        if (boost::algorithm::iequals(path.extension().string(), ".3mf") && !project_3mf_safe(path, why))
            return fail(400, "post_process", why);
        if (boost::algorithm::iequals(path.extension().string(), ".obj") && !obj_safe(path, why))
            return fail(400, "bad_path", why);
        checked.push_back(path);
    }
    Plater* plater = wxGetApp().plater();
    if (new_project) {
        if (plater->is_project_dirty())
            return fail(409, "unsaved_changes", "The project has unsaved changes. TS saves or discards them first.");
        plater->new_project(true, true);
    }
    reset_jobs();
    std::vector<size_t> loaded = plater->load_files(checked);
    json                out    = plates_json();
    out["loaded_count"]        = loaded.size();
    out["modal_after"]         = modal_open();
    return ok(out);
}

// Edit distance, for the close matches of an unknown preset name.
size_t edit_distance(const std::string& a, const std::string& b)
{
    std::vector<size_t> row(b.size() + 1);
    for (size_t j = 0; j <= b.size(); ++j)
        row[j] = j;
    for (size_t i = 1; i <= a.size(); ++i) {
        size_t diag = row[0];
        row[0]      = i;
        for (size_t j = 1; j <= b.size(); ++j) {
            const size_t up = row[j];
            row[j]          = std::min({row[j] + 1, row[j - 1] + 1, diag + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diag            = up;
        }
    }
    return row[b.size()];
}

bool usable(const Preset* preset) { return preset != nullptr && preset->is_visible && preset->is_compatible; }

GuiResult unknown_preset(PresetCollection& collection, const std::string& name)
{
    std::vector<std::pair<size_t, std::string>> scored;
    const std::string wanted = boost::algorithm::to_lower_copy(name);
    for (const Preset& preset : collection) {
        if (!usable(&preset) || preset.is_default)
            continue;
        scored.emplace_back(edit_distance(wanted, boost::algorithm::to_lower_copy(preset.name)), preset.name);
    }
    std::sort(scored.begin(), scored.end());
    json close = json::array();
    for (size_t i = 0; i < scored.size() && i < 5; ++i)
        close.push_back(scored[i].second);
    GuiResult out = fail(404, "unknown_preset", "No visible, compatible preset has the name '" + name + "'.");
    json      j   = json::parse(out.body);
    j["error"]["close_matches"] = close;
    out.body                    = dump(j);
    return out;
}

// Selects one printer or process preset by name, and checks the selection:
// select_preset selects another preset for an unknown name (spike 2026-11-30).
GuiResult select_tab_preset(Preset::Type type, PresetCollection& collection, const std::string& name)
{
    if (!usable(collection.find_preset(name, false)))
        return unknown_preset(collection, name);
    Tab* tab = wxGetApp().get_tab(type);
    if (tab == nullptr)
        return fail(500, "internal", "The window has no tab for this preset type.");
    if (!tab->select_preset(name))
        return fail(409, "preset_not_selected", "The window did not select '" + name + "'.");
    wxGetApp().plater()->on_config_change(wxGetApp().preset_bundle->full_config());
    if (collection.get_selected_preset_name() != name)
        return fail(500, "preset_mismatch", "The window selected '" + collection.get_selected_preset_name() +
                                                "', not '" + name + "'.");
    return ok(json::object());
}

GuiResult action_presets(const std::string& printer, const std::string& process, const std::vector<std::string>& filaments)
{
    GuiResult blocked;
    if (post_blocked(blocked))
        return blocked;
    // UnsavedChangesDialog opens for a dirty preset: never select over one (fact 13).
    for (const auto& entry : {std::make_pair("printer", Preset::TYPE_PRINTER), std::make_pair("process", Preset::TYPE_PRINT),
                              std::make_pair("filament", Preset::TYPE_FILAMENT)}) {
        Tab* tab = wxGetApp().get_tab(entry.second);
        if (tab != nullptr && tab->current_preset_is_dirty())
            return fail(409, "unsaved_preset", std::string("The ") + entry.first +
                                                   " preset has unsaved changes. TS saves or discards them first.");
    }
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!printer.empty()) {
        GuiResult r = select_tab_preset(Preset::TYPE_PRINTER, bundle->printers, printer);
        if (r.status != 200)
            return r;
    }
    if (!process.empty()) {
        GuiResult r = select_tab_preset(Preset::TYPE_PRINT, bundle->prints, process);
        if (r.status != 200)
            return r;
    }
    for (size_t slot = 0; slot < filaments.size(); ++slot) {
        const std::string& name = filaments[slot];
        if (name.empty())
            continue;  // keep this slot
        if (slot >= bundle->filament_presets.size())
            return fail(400, "bad_request", "The project has " + std::to_string(bundle->filament_presets.size()) +
                                                " filament slots.");
        if (!usable(bundle->filaments.find_preset(name, false)))
            return unknown_preset(bundle->filaments, name);
        // The steps of Plater::priv::on_select_preset (private), checked by spike 2026-11-30.
        bundle->set_filament_preset(slot, name);
        wxGetApp().plater()->update_project_dirty_from_presets();
        bundle->export_selections(*wxGetApp().app_config);
        wxGetApp().sidebar().update_dynamic_filament_list();
        wxGetApp().sidebar().update_mixed_filament_panel(false);
        wxGetApp().plater()->reset_scene_filament_source_snapshot();
        // With one filament, full_config() reads the filament tab's edited preset,
        // not filament_presets[0]: upstream also selects it in the tab (Plater.cpp:13079-13088).
        if (!wxGetApp().sidebar().is_multifilament()) {
            Tab* tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT);
            if (tab == nullptr || !tab->select_preset(name))
                return fail(409, "preset_not_selected", "The window did not select '" + name + "'.");
            if (bundle->filaments.get_selected_preset_name() != name)
                return fail(500, "preset_mismatch", "The filament tab selected '" +
                                                        bundle->filaments.get_selected_preset_name() + "', not '" + name + "'.");
        }
        wxGetApp().plater()->on_config_change(bundle->full_config());
        if (bundle->filament_presets[slot] != name)
            return fail(500, "preset_mismatch", "Filament slot " + std::to_string(slot) + " has '" +
                                                    bundle->filament_presets[slot] + "', not '" + name + "'.");
    }
    reset_jobs();
    json out           = selected_presets_json();
    out["modal_after"] = modal_open();
    return ok(out);
}

// The keys V1 refuses: creality-mcp creality_mcp/overrides.py BLOCKED_KEYS.
bool refused_key(const std::string& key)
{
    static const std::set<std::string> blocked = {"post_process", "filename_format", "compatible_printers",
                                                  "compatible_printers_condition", "from", "inherits",
                                                  "instantiation", "is_custom_defined", "name", "setting_id",
                                                  "type", "version"};
    return blocked.count(key) != 0 || boost::algorithm::ends_with(key, "_settings_id");
}

GuiResult action_overrides(const json& body)
{
    GuiResult blocked;
    if (post_blocked(blocked))
        return blocked;
    if (body.empty())
        return fail(400, "bad_request", "The body names no setting.");
    PresetBundle*            bundle  = wxGetApp().preset_bundle;
    const DynamicPrintConfig& current = bundle->prints.get_edited_preset().config;
    DynamicPrintConfig       delta;
    json                     changed = json::object();
    for (auto it = body.begin(); it != body.end(); ++it) {
        const std::string& key = it.key();
        if (refused_key(key))
            return fail(400, "refused_key", "The setting '" + key + "' cannot be changed.");
        if (!current.has(key))
            return fail(400, "unknown_key", "'" + key + "' is not a process setting.");
        std::string text;
        const json& value = it.value();
        if (value.is_string())
            text = value.get<std::string>();
        else if (value.is_boolean())
            text = value.get<bool>() ? "1" : "0";
        else if (value.is_number())
            text = value.dump();
        else
            return fail(400, "bad_value", "The value of '" + key + "' must be a string, a number or a bool.");
        if (text.find_first_of(std::string(";\n\r\0", 4)) != std::string::npos)
            return fail(400, "bad_value", "The value of '" + key + "' has a ';', a line break or a NUL.");
        try {
            delta.set_deserialize_strict(key, text);
        } catch (const std::exception&) {
            return fail(400, "bad_value", "'" + text + "' is not a value for '" + key + "'.");
        }
        if (!delta.has(key))
            return fail(400, "unknown_key", "'" + key + "' is an old name of a setting. Use the current name.");
        changed[key] = {{"old", current.opt_serialize(key)}, {"new", delta.opt_serialize(key)}};
    }
    // Reply first: Tab::update() can open a dialog for a value that conflicts
    // with another setting. The next POST then gets 409 modal.
    reset_jobs();
    {
        std::lock_guard<std::mutex> lock(s_snapshot_mutex);
        s_snapshot.override_error.clear();
    }
    wxGetApp().CallAfter([delta]() {
        if (wxGetApp().is_closing())
            return;
        std::string error;
        try {
            if (Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINT))
                tab->load_config(delta);
            if (Plater* plater = wxGetApp().plater())
                plater->on_config_change(wxGetApp().preset_bundle->full_config());
        } catch (const std::exception& e) {
            error = e.what();
        } catch (...) {
            error = "unknown exception";
        }
        if (!error.empty()) {
            // An exception must not reach the wx event loop; GET /status shows it.
            BOOST_LOG_TRIVIAL(error) << "automation: override apply failed: " << error;
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            s_snapshot.override_error = error;
        }
        refresh_snapshot();
    });
    return ok({{"changed", changed}});
}

GuiResult action_slice(int plate_index)
{
    GuiResult blocked;
    if (post_blocked(blocked))
        return blocked;
    Plater*        plater = wxGetApp().plater();
    PartPlateList& list   = plater->get_partplate_list();
    if (plate_index < 0)
        plate_index = list.get_curr_plate_index();
    PartPlate* plate = list.get_plate(plate_index);
    if (plate == nullptr)
        return fail(400, "bad_request", "No plate has the index " + std::to_string(plate_index) + ".");
    if (plate->get_objects_on_this_plate().empty())
        return fail(409, "empty_plate", "The plate has no object.");
    if (active_post_process())
        return fail(409, "post_process", "The active settings have a post_process script. TS removes it first.");
    plater->select_plate(plate_index);
    {
        std::lock_guard<std::mutex> lock(s_snapshot_mutex);
        s_snapshot.slice.start(plate_index, std::string());
    }
    plater->reslice();
    // reslice() returns with no event when it does not start (an error state, an
    // object off the bed, a gizmo in use): it sets the slicing flag at once when it starts.
    if (!plater->is_background_process_slicing() && !plate->is_slice_result_valid()) {
        std::lock_guard<std::mutex> lock(s_snapshot_mutex);
        s_snapshot.slice.fail("slice_not_started");
        return fail(409, "slice_not_started", "The window did not start the slice. See the notifications in the window.");
    }
    return ok({{"started", true}, {"plate", plate_index}});
}

GuiResult action_export(int plate_index, const std::string& raw_path)
{
    GuiResult blocked;
    if (post_blocked(blocked))
        return blocked;
    boost::filesystem::path checked;
    std::string             why;
    if (!path_in_job_root(raw_path, checked, why))
        return fail(400, "bad_path", why);
    if (!boost::algorithm::iequals(checked.extension().string(), ".gcode"))
        return fail(400, "bad_path", "The extension must be .gcode.");
    boost::system::error_code ec;
    if (!boost::filesystem::is_directory(checked.parent_path(), ec))
        return fail(400, "bad_path", "The parent folder does not exist.");
    Plater*        plater = wxGetApp().plater();
    PartPlateList& list   = plater->get_partplate_list();
    if (plate_index < 0)
        plate_index = list.get_curr_plate_index();
    PartPlate* plate = list.get_plate(plate_index);
    if (plate == nullptr)
        return fail(400, "bad_request", "No plate has the index " + std::to_string(plate_index) + ".");
    if (active_post_process())
        return fail(409, "post_process", "The active settings have a post_process script. TS removes it first.");
    plater->select_plate(plate_index);
    if (!plate->is_slice_result_ready_for_export())
        return fail(409, "not_sliced", "The plate has no sliced result to export. Slice it first.");
    // Delete an old file first: "the file exists" is the end signal of the export,
    // and a hard link would point the write outside the job root.
    if (boost::filesystem::exists(checked, ec)) {
        if (!boost::filesystem::is_regular_file(checked, ec))
            return fail(400, "bad_path", "The path exists and is not a file.");
        boost::filesystem::remove(checked, ec);
        if (ec)
            return fail(409, "file_in_use", "The old file cannot be replaced: " + ec.message());
    }
    const std::string path_utf8 = boost::nowide::narrow(checked.wstring());
    {
        std::lock_guard<std::mutex> lock(s_snapshot_mutex);
        s_snapshot.exported.start(plate_index, path_utf8);
    }
    // export_gcode() returns with no export for an invalid update or another export
    // (Plater.cpp:11897-11908); only the GUI thread clears the export path.
    if (!plater->export_gcode_to_path(checked, false) || !plater->is_export_scheduled()) {
        std::lock_guard<std::mutex> lock(s_snapshot_mutex);
        s_snapshot.exported = JobState();
        return fail(409, "export_not_started", "The window did not start the export.");
    }
    return ok({{"started", true}, {"plate", plate_index}, {"path", path_utf8}});
}

// A test dialog that closes by itself (smoke case "modal").
GuiResult debug_dialog(int seconds)
{
    seconds = std::max(1, std::min(30, seconds));
    // Reply first; the dialog opens in a later event.
    wxGetApp().CallAfter([seconds]() {
        if (wxGetApp().is_closing())
            return;
        wxDialog dlg(wxGetApp().mainframe, wxID_ANY, wxString("creality-mcp automation test (closes by itself)"),
                     wxDefaultPosition, wxSize(420, 120));
        wxTimer  timer;
        timer.Bind(wxEVT_TIMER, [&dlg](wxTimerEvent&) {
            if (dlg.IsModal())
                dlg.EndModal(wxID_OK);
        });
        timer.StartOnce(seconds * 1000);
        dlg.ShowModal();
    });
    return ok({{"started", true}, {"seconds", seconds}});
}

bool parse_body(const AutomationRequest& request, json& out, const AutomationReply& reply)
{
    out = json::parse(request.body, nullptr, false);
    if (out.is_discarded() || !out.is_object()) {
        reply(400, AutomationApi::error_json("bad_request", "The body must be a JSON object."));
        return false;
    }
    return true;
}

std::vector<std::string> string_list(const json& body, const char* key)
{
    std::vector<std::string> out;
    if (body.contains(key)) {
        if (!body[key].is_array())
            throw std::invalid_argument(key);
        for (const json& item : body[key])
            out.push_back(item.get<std::string>());  // a non-string throws: 400
    }
    return out;
}

void dispatch(const std::string& route, const AutomationRequest& request, boost::asio::io_service& io,
              AutomationReply reply)
{
    if (request.method == "GET") {
        if (route == "status") {
            reply(200, dump(snapshot_status()));
        } else if (route == "slice" || route == "export") {
            std::lock_guard<std::mutex> lock(s_snapshot_mutex);
            reply(200, dump(route == "slice" ? s_snapshot.slice.to_json() : s_snapshot.exported.to_json()));
        } else {
            reply(404, AutomationApi::error_json("not_found", "No such route."));
        }
        return;
    }

    json body;
    if (!parse_body(request, body, reply))
        return;

    if (route == "models") {
        const std::vector<std::string> paths       = string_list(body, "paths");
        const bool                     new_project = body.value("new_project", false);
        if (paths.empty()) {
            reply(400, AutomationApi::error_json("bad_request", "paths[] is empty."));
            return;
        }
        run_on_gui(io, reply, [paths, new_project]() { return action_models(paths, new_project); }, true);
    } else if (route == "presets") {
        const std::string              printer   = body.value("printer", std::string());
        const std::string              process   = body.value("process", std::string());
        const std::vector<std::string> filaments = string_list(body, "filaments");
        if (printer.empty() && process.empty() && filaments.empty()) {
            reply(400, AutomationApi::error_json("bad_request", "Name a printer, a process or filaments[]."));
            return;
        }
        run_on_gui(io, reply, [printer, process, filaments]() { return action_presets(printer, process, filaments); }, true);
    } else if (route == "overrides") {
        run_on_gui(io, reply, [body]() { return action_overrides(body); }, true);
    } else if (route == "slice") {
        const int plate = body.value("plate", -1);
        run_on_gui(io, reply, [plate]() { return action_slice(plate); }, true);
    } else if (route == "export") {
        const int         plate = body.value("plate", -1);
        const std::string path  = body.value("path", std::string());
        run_on_gui(io, reply, [plate, path]() { return action_export(plate, path); }, true);
    } else if (route == "debug/dialog") {
        const int seconds = body.value("seconds", 10);
        run_on_gui(io, reply, [seconds]() { return debug_dialog(seconds); }, false);
    } else {
        reply(404, AutomationApi::error_json("not_found", "No such route."));
    }
}

} // namespace

void AutomationApi::init_server()
{
    const bool on = wxGetApp().app_config != nullptr && wxGetApp().app_config->get_bool("automation_api");
    BOOST_LOG_TRIVIAL(info) << "automation: api is " << (on ? "on" : "off");
    const std::string session_file = data_dir() + "/automation.json";
    if (!on) {
        // A crash or a hard stop leaves the file of the last run: a client must
        // not find an old port and token while the switch is off.
        boost::system::error_code ec;
        boost::filesystem::remove(boost::filesystem::path(boost::nowide::widen(session_file)), ec);
        return;
    }
    s_token        = make_token();
    s_session_file = session_file;
    const json session = {{"port", wxGetApp().get_server()->get_port()}, {"token", s_token},
                          {"pid", static_cast<unsigned long>(wxGetProcessId())}, {"version", CREALITYPRINT_VERSION}};
    if (!write_session_file(s_session_file, session)) {
        // No file, no caller: keep the API off. Never log the token.
        BOOST_LOG_TRIVIAL(error) << "automation: cannot write the session file; the api stays off";
        s_session_file.clear();
        return;
    }
    s_enabled.store(true);
    BOOST_LOG_TRIVIAL(info) << "automation: session file written, port " << wxGetApp().get_server()->get_port();
}

bool AutomationApi::enabled() { return s_enabled.load(); }

void AutomationApi::init_gui()
{
    if (!enabled())
        return;
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    if (s_bound_plater != plater) {
        // A new main frame (a language change) has a new plater.
        plater->Bind(EVT_SLICING_UPDATE, &on_slicing_update);
        plater->Bind(EVT_PROCESS_COMPLETED, &on_process_completed);
        plater->Bind(EVT_EXPORT_FINISHED, &on_export_finished);
        s_bound_plater = plater;
    }
    if (s_timer == nullptr) {
        s_timer = new wxTimer();
        s_timer->Bind(wxEVT_TIMER, &on_timer);
        s_timer->Start(1000);
    }
    // The tabs and the presets exist only after the constructor ends.
    wxGetApp().CallAfter([]() { refresh_snapshot(); });
}

void AutomationApi::shutdown()
{
    // A language or LOD change recreates the main frame through this path:
    // keep the session; init_gui of the new frame starts the timer again.
    const bool recreating = wxGetApp().is_recreating_gui();
    if (!recreating)
        s_enabled.store(false);
    if (s_timer != nullptr) {
        s_timer->Stop();
        s_timer->Unbind(wxEVT_TIMER, &on_timer);
        delete s_timer;
        s_timer = nullptr;
    }
    if (s_bound_plater != nullptr && s_bound_plater == wxGetApp().plater()) {
        s_bound_plater->Unbind(EVT_SLICING_UPDATE, &on_slicing_update);
        s_bound_plater->Unbind(EVT_PROCESS_COMPLETED, &on_process_completed);
        s_bound_plater->Unbind(EVT_EXPORT_FINISHED, &on_export_finished);
    }
    s_bound_plater = nullptr;
    if (!recreating && !s_session_file.empty()) {
        boost::system::error_code ec;
        boost::filesystem::remove(boost::filesystem::path(boost::nowide::widen(s_session_file)), ec);
        s_session_file.clear();
    }
}

void AutomationApi::handle(const AutomationRequest& request, boost::asio::io_service& io, AutomationReply reply)
{
    if (!enabled()) {
        reply(404, error_json("not_found", "No such route."));
        return;
    }
    if (!request_allowed(request, reply))
        return;
    if (!authorized(request, reply))
        return;

    std::string path = request.url.substr(0, request.url.find('?'));
    const std::string prefix(ROUTE_PREFIX);
    if (path.compare(0, prefix.size(), prefix) != 0) {
        reply(404, error_json("not_found", "No such route."));
        return;
    }
    path.erase(0, prefix.size());
    // An exception here would end io_service.run() and stop the server.
    try {
        dispatch(path, request, io, reply);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "automation: bad request: " << e.what();
        reply(400, error_json("bad_request", "A field of the body has the wrong type."));
    }
}

std::string AutomationApi::http_response(int status, const std::string& json_body)
{
    const char* text = "Error";
    switch (status) {
    case 200: text = "OK"; break;
    case 400: text = "Bad Request"; break;
    case 401: text = "Unauthorized"; break;
    case 403: text = "Forbidden"; break;
    case 404: text = "Not Found"; break;
    case 409: text = "Conflict"; break;
    case 411: text = "Length Required"; break;
    case 413: text = "Payload Too Large"; break;
    case 500: text = "Internal Server Error"; break;
    case 504: text = "Gateway Timeout"; break;
    default: break;
    }
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + text + "\r\n";
    out += "content-type: application/json\r\n";
    out += "content-length: " + std::to_string(json_body.size()) + "\r\n";
    out += "connection: close\r\n\r\n";
    out += json_body;
    return out;
}

std::string AutomationApi::error_json(const std::string& code, const std::string& message)
{
    return dump({{"error", {{"code", code}, {"message", message}}}});
}

}} // namespace Slic3r::GUI
