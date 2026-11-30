#include "HttpServer.hpp"
#include "AutomationApi.hpp"

#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "Tab.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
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
            if (exclusive)
                s_in_action = false;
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
    // The same walk on the path as given: weakly_canonical can resolve a link away.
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
    out = canonical;
    return true;
}

// http_server thread. Guards that hold before the token of task 3 exists:
// a web page in a browser on this machine can reach the loopback port.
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

// ---- spike routes (plan task 1; task 3 deletes them) -----------------------

GuiResult spike_load(const std::vector<std::string>& paths)
{
    std::vector<boost::filesystem::path> checked;
    for (const std::string& raw : paths) {
        boost::filesystem::path path;
        std::string             why;
        if (!path_in_job_root(raw, path, why))
            return fail(400, "bad_path", why);
        boost::system::error_code ec;
        if (!boost::filesystem::is_regular_file(path, ec))
            return fail(400, "bad_path", "The file does not exist.");
        checked.push_back(path);
    }
    Plater*             plater = wxGetApp().plater();
    std::vector<size_t> loaded = plater->load_files(checked);
    json                out    = plates_json();
    out["loaded_count"]        = loaded.size();
    out["modal_after"]         = modal_open();
    return ok(out);
}

GuiResult spike_slice_start(int plate)
{
    Plater* plater = wxGetApp().plater();
    int     ret    = plater->select_plate(plate);
    plater->reslice();
    return ok({{"started", true}, {"select_plate_result", ret},
               {"slicing", plater->is_background_process_slicing()}});
}

GuiResult spike_slice_state()
{
    Plater*    plater = wxGetApp().plater();
    PartPlate* plate  = plater->get_partplate_list().get_curr_plate();
    json       out    = {{"slicing", plater->is_background_process_slicing()},
                         {"plate", plater->get_partplate_list().get_curr_plate_index()}};
    if (plate != nullptr) {
        out["valid"]            = plate->is_slice_result_valid();
        out["ready_for_export"] = plate->is_slice_result_ready_for_export();
        if (GCodeProcessorResult* result = plate->get_slice_result()) {
            out["moves"]      = result->moves.size();
            out["time_s"]     = result->print_statistics.modes[0].time;
            out["gcode_file"] = result->filename;
        }
    }
    return ok(out);
}

GuiResult spike_preset(const std::string& type, const std::string& name, int slot, bool allow_dirty)
{
    Preset::Type preset_type;
    if (type == "printer")
        preset_type = Preset::TYPE_PRINTER;
    else if (type == "process")
        preset_type = Preset::TYPE_PRINT;
    else if (type == "filament")
        preset_type = Preset::TYPE_FILAMENT;
    else
        return fail(400, "bad_request", "type is printer, process or filament");

    json out;
    json dirty;
    for (const auto& entry : {std::make_pair("printer", Preset::TYPE_PRINTER),
                              std::make_pair("process", Preset::TYPE_PRINT),
                              std::make_pair("filament", Preset::TYPE_FILAMENT)}) {
        Tab* tab            = wxGetApp().get_tab(entry.second);
        dirty[entry.first]  = tab != nullptr && tab->current_preset_is_dirty();
    }
    out["dirty_before"]    = dirty;
    out["selected_before"] = selected_presets_json();
    const bool any_dirty   = dirty["printer"].get<bool>() || dirty["process"].get<bool>() || dirty["filament"].get<bool>();
    if (any_dirty && !allow_dirty) {
        out["selected"] = false;
        out["reason"]   = "a preset has changes; pass allow_dirty to try";
        return ok(out);
    }

    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (preset_type == Preset::TYPE_FILAMENT && slot >= 0) {
        if (slot >= int(bundle->filament_presets.size()))
            return fail(400, "bad_request", "slot is out of range");
        // The steps of Plater::priv::on_select_preset (private).
        bundle->set_filament_preset(size_t(slot), name);
        wxGetApp().plater()->update_project_dirty_from_presets();
        bundle->export_selections(*wxGetApp().app_config);
        wxGetApp().sidebar().update_dynamic_filament_list();
        out["select_result"] = true;
    } else {
        Tab* tab = wxGetApp().get_tab(preset_type);
        if (tab == nullptr)
            return fail(500, "internal", "no tab for this preset type");
        out["select_result"] = tab->select_preset(name);
    }
    wxGetApp().plater()->on_config_change(bundle->full_config());
    out["selected_after"] = selected_presets_json();
    out["modal_after"]    = modal_open();
    return ok(out);
}

GuiResult spike_export(const std::string& path)
{
    boost::filesystem::path checked;
    std::string             why;
    if (!path_in_job_root(path, checked, why))
        return fail(400, "bad_path", why);
    boost::system::error_code ec;
    if (!boost::algorithm::iequals(checked.extension().string(), ".gcode"))
        return fail(400, "bad_path", "The extension must be .gcode.");
    if (!boost::filesystem::is_directory(checked.parent_path(), ec))
        return fail(400, "bad_path", "The parent folder does not exist.");
    Plater* plater = wxGetApp().plater();
    bool    ret    = plater->export_gcode_to_path(checked, false);
    return ok({{"export_result", ret}, {"modal_after", modal_open()}});
}

GuiResult spike_dialog(int seconds)
{
    if (seconds < 1)
        seconds = 1;
    if (seconds > 30)
        seconds = 30;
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

void handle_spike(const std::string& name, const AutomationRequest& request, boost::asio::io_service& io,
                  AutomationReply reply)
{
    const bool get  = request.method == "GET";
    const bool post = request.method == "POST";

    if (name == "ping" && get) {
        reply(200, dump({{"pong", true}, {"thread", "http_server"}}));
        return;
    }
    if (name == "ping_gui" && get) {
        run_on_gui(io, reply, []() { return ok({{"pong", true}, {"thread", "gui"}, {"modal", modal_open()}}); }, false);
        return;
    }
    if (name == "modal" && get) {
        run_on_gui(io, reply, []() { return ok({{"modal", modal_open()}, {"in_action", s_in_action}}); }, false);
        return;
    }
    if (name == "plates" && get) {
        run_on_gui(io, reply, []() {
            json out       = plates_json();
            out["presets"] = selected_presets_json();
            return ok(out);
        }, false);
        return;
    }
    if (name == "slice" && get) {
        run_on_gui(io, reply, []() { return spike_slice_state(); }, false);
        return;
    }
    if (!post) {
        reply(404, AutomationApi::error_json("not_found", "No such route."));
        return;
    }

    if (name == "echo") {
        json headers = json::object();
        for (const auto& h : request.headers)
            headers[h.first] = h.first == "authorization" ? std::string("<hidden>") : h.second;
        reply(200, dump({{"method", request.method}, {"url", request.url}, {"headers", headers},
                         {"body_length", request.body.size()}}));
        return;
    }

    json body;
    if (!parse_body(request, body, reply))
        return;

    if (name == "load") {
        std::vector<std::string> paths;
        if (body.contains("paths") && body["paths"].is_array()) {
            for (const auto& p : body["paths"]) {
                if (p.is_string())
                    paths.push_back(p.get<std::string>());
            }
        }
        if (paths.empty()) {
            reply(400, AutomationApi::error_json("bad_request", "paths[] is empty."));
            return;
        }
        run_on_gui(io, reply, [paths]() { return spike_load(paths); }, true);
    } else if (name == "slice") {
        const int plate = body.value("plate", 0);
        run_on_gui(io, reply, [plate]() { return spike_slice_start(plate); }, true);
    } else if (name == "preset") {
        const std::string type        = body.value("type", std::string());
        const std::string preset_name = body.value("name", std::string());
        const int         slot        = body.value("slot", -1);
        const bool        allow_dirty = body.value("allow_dirty", false);
        run_on_gui(io, reply, [type, preset_name, slot, allow_dirty]() {
            return spike_preset(type, preset_name, slot, allow_dirty);
        }, true);
    } else if (name == "export") {
        const std::string path = body.value("path", std::string());
        run_on_gui(io, reply, [path]() { return spike_export(path); }, true);
    } else if (name == "dialog") {
        const int seconds = body.value("seconds", 10);
        run_on_gui(io, reply, [seconds]() { return spike_dialog(seconds); }, false);
    } else {
        reply(404, AutomationApi::error_json("not_found", "No such route."));
    }
}

} // namespace

void AutomationApi::init_server()
{
    const bool on = wxGetApp().app_config != nullptr && wxGetApp().app_config->get_bool("automation_api");
    s_enabled.store(on);
    BOOST_LOG_TRIVIAL(info) << "automation: api is " << (on ? "on" : "off");
}

bool AutomationApi::enabled() { return s_enabled.load(); }

void AutomationApi::handle(const AutomationRequest& request, boost::asio::io_service& io, AutomationReply reply)
{
    if (!enabled()) {
        reply(404, error_json("not_found", "No such route."));
        return;
    }
    if (!request_allowed(request, reply))
        return;

    std::string path = request.url.substr(0, request.url.find('?'));
    const std::string prefix(ROUTE_PREFIX);
    if (path.compare(0, prefix.size(), prefix) != 0) {
        reply(404, error_json("not_found", "No such route."));
        return;
    }
    path.erase(0, prefix.size());

    const std::string spike_prefix("spike/");
    if (path.compare(0, spike_prefix.size(), spike_prefix) == 0) {
        // An exception here would end io_service.run() and stop the server.
        try {
            handle_spike(path.substr(spike_prefix.size()), request, io, reply);
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "automation: bad request: " << e.what();
            reply(400, error_json("bad_request", "A field of the body has the wrong type."));
        }
        return;
    }
    reply(404, error_json("not_found", "No such route."));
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
