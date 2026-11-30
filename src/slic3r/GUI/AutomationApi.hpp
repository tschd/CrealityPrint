#ifndef slic3r_GUI_AutomationApi_hpp_
#define slic3r_GUI_AutomationApi_hpp_

// creality-mcp automation API (fork only, off by default).
// Routes under /automation/v1/ let a local caller drive the open window.
// Spec: creality-mcp docs/plans/2026-11-28-creality-mcp-v1.5-gui-spec.md

#include <functional>
#include <map>
#include <string>

#include <boost/asio.hpp>

namespace Slic3r { namespace GUI {

struct AutomationRequest
{
    std::string method;
    std::string url; // as sent, with the query
    std::map<std::string, std::string> headers; // lowercase names, trimmed names and values
    std::string body;
};

// Only the http_server thread calls a reply, one time.
using AutomationReply = std::function<void(int status, const std::string& json_body)>;

class AutomationApi
{
public:
    // GUI thread, one time, after the HTTP server started. Reads the switch.
    // Makes the token and writes <data_dir()>/automation.json.
    static void init_server();
    static bool enabled();
    // GUI thread, after the plater exists: the status snapshot and its events.
    static void init_gui();
    // GUI thread, at exit: deletes automation.json, stops the timer.
    static void shutdown();

    // http_server thread. Never waits for the GUI thread.
    static void handle(const AutomationRequest& request, boost::asio::io_service& io, AutomationReply reply);

    static std::string http_response(int status, const std::string& json_body);
    static std::string error_json(const std::string& code, const std::string& message);
};

}} // namespace Slic3r::GUI

#endif
