#include "control.hpp"
#include <algorithm>
#include <cstdio>

namespace dc
{
namespace
{
j::json property(std::string type, std::string description = "")
{
    j::json out = {{"type", type}};
    if (!description.empty())
        out["description"] = description;
    return out;
}

j::json string_enum(std::initializer_list<const char *> values)
{
    auto p = property("string");
    p["enum"] = values;
    return p;
}

// Describe a structured result with fields and the subset required on success.
j::json object_schema(j::json fields, j::json required)
{
    return {{"type", "object"}, {"properties", std::move(fields)}, {"required", std::move(required)}};
}

// Publish the structured MCP response contracts for the tools in list.
void describe_outputs(j::json &list)
{
    auto s = property("string"), b = property("boolean"), i = property("integer");
    auto obj = property("object");
    auto objects = j::json{{"type", "array"}, {"items", obj}};
    auto rect = object_schema({{"x", i}, {"y", i}, {"width", i}, {"height", i}},
                              {"x", "y", "width", "height"});

    auto element = object_schema(
        {{"element_id", s}, {"name", s}, {"automation_id", s}, {"control_type", i},
         {"enabled", b}, {"focused", b}, {"password", b}, {"value", s}, {"text", s},
         {"bounds", {{"anyOf", j::json::array({rect, property("null")})}}},
         {"patterns", {{"type", "array"}, {"items", s}}}, {"parent_id", s}, {"depth", i}},
        {"element_id", "name", "automation_id", "control_type", "enabled", "focused", "password", "patterns"});

    auto tree = object_schema({{"observation_id", s}, {"truncated", b},
                               {"elements", {{"type", "array"}, {"items", element}}}},
                              {"observation_id", "truncated", "elements"});
    auto image = object_schema({{"width", i}, {"height", i}, {"mime_type", s}, {"backend", s},
                                {"timings_ms", obj}}, {"width", "height", "mime_type"});
    auto observation = object_schema(
        {{"window_id", s}, {"observation_id", s}, {"observed_at_utc", s}, {"steady_ms", i},
         {"geometry", rect}, {"dpi", i}, {"coordinate_mapping_valid", b},
         {"image_to_screen", {{"type", j::json::array({"object", "null"})}}},
         {"blocked_regions", objects}, {"image", image}, {"accessibility", tree}},
        {"window_id", "observation_id", "observed_at_utc", "geometry", "dpi", "coordinate_mapping_valid"});

    auto state = object_schema({{"active", b}, {"paused", b}, {"task_id", s}, {"phase", s},
                                {"session_authorized", b}}, {"active", "paused", "task_id", "phase"});
    auto action = object_schema({{"outcome", s}, {"window_id", s}, {"action_performed", b},
                                 {"focus_only", b}, {"observation", obj}, {"observation_error", obj},
                                 {"wait", object_schema({{"condition", s}, {"status", s}, {"elapsed_ms", i}},
                                                        {"condition", "status", "elapsed_ms"})},
                                 {"windows", objects}}, {"outcome"});

    for (auto &tool : list)
    {
        auto name = tool.at("name").get<std::string>();
        j::json schema;
        if (name == "observe")
            schema = observation;
        else if (name == "get_element" || name == "find_element")
            schema = element;
        else if (name == "list_apps" || name == "list_windows")
        {
            auto field = name == "list_apps" ? "apps" : "windows";
            schema = object_schema({{field, objects}}, j::json::array({field}));
        }
        else if (name == "diagnostics")
            schema = object_schema({{"version", s}, {"protocol_version", s}, {"state", state},
                                    {"timeouts", obj}}, {"version", "protocol_version", "state", "timeouts"});
        else if (name == "report_agent_status")
            schema = object_schema({{"accepted", b}, {"phase", s}, {"ttl_seconds", i}}, {"accepted", "phase"});
        else if (name == "begin_task" || name == "end_task" || name == "stop" || name == "resume")
            schema = state;
        else if (name == "launch_app")
            schema = object_schema({{"pid", i}, {"windows", objects}, {"outcome", s}}, {"pid", "windows", "outcome"});
        else
            schema = action;
        // Tool errors also carry structuredContent. Keep both variants valid.
        schema["anyOf"] = j::json::array({j::json{{"required", schema.at("required")}},
                                       j::json{{"required", j::json::array({"error", "outcome"})}}});
        schema.erase("required");
        auto failure = object_schema({{"code", s}, {"message", s}}, {"code", "message"});
        schema["properties"]["error"] = schema["properties"].contains("active")
            ? j::json{{"anyOf", j::json::array({s, failure})}} : failure;
        tool["outputSchema"] = std::move(schema);
    }
}

j::json error_content(Error const &e, double elapsed)
{
    j::json data = {{"outcome", e.unknown ? "unknown" : "rejected"},
                 {"error",
                  {{"code", e.code},
                   {"message", e.what()},
                   {"stage", e.stage},
                   {"hresult", e.hresult},
                   {"elapsed_ms", elapsed}}}};
    if (e.stage == "focus")
        data["foreground_permission"] = foreground_information();
    return {{"isError", true},
            {"structuredContent", data},
            {"content", j::json::array({{{"type", "text"}, {"text", data.dump()}}})}};
}

void validate(j::json const &schema, j::json const &value, std::string path = "arguments")
{
    if (schema.contains("type"))
    {
        auto t = schema["type"].get<std::string>();
        bool ok = (t == "object" && value.is_object()) || (t == "array" && value.is_array()) ||
                  (t == "string" && value.is_string()) || (t == "boolean" && value.is_boolean()) ||
                  (t == "integer" && value.is_number_integer()) || (t == "number" && value.is_number());
        if (!ok)
            throw Error("INVALID_ARGUMENT", path + " has the wrong type");
    }

    if (schema.contains("enum") &&
        std::find(schema["enum"].begin(), schema["enum"].end(), value) == schema["enum"].end())
        throw Error("INVALID_ARGUMENT", path + " has an unsupported value");
    if (value.is_object())
    {
        if (value.size() < schema.value("minProperties", size_t(0)))
            throw Error("INVALID_ARGUMENT", path + " needs at least one locator filter");
        for (auto const &key : schema.value("required", j::json::array()))
            if (!value.contains(key.get<std::string>()))
                throw Error("INVALID_ARGUMENT", path + " is missing " + key.get<std::string>());
        for (auto it = value.begin(); it != value.end(); ++it)
        {
            if (!schema["properties"].contains(it.key()))
                throw Error("INVALID_ARGUMENT", path + " contains unknown property " + it.key());
            validate(schema["properties"][it.key()], it.value(), path + "." + it.key());
        }
    }

    if (value.is_array() && schema.contains("items"))
        for (auto const &item : value)
            validate(schema["items"], item, path + "[]");
}

// Reject incomplete wait conditions before performing the associated action.
void validate_wait(j::json const &wait)
{
    auto condition = wait.at("condition").get<std::string>();
    bool element = condition == "element_present" || condition == "element_absent";
    bool titledWindow = condition == "window_present";
    bool hasName = wait.contains("name");
    bool hasAutomationId = wait.contains("automation_id");
    bool hasValue = wait.contains("value_contains");
    if ((element && !hasName && !hasAutomationId) || (!element && (hasName || hasAutomationId || hasValue)) ||
        wait.contains("window_title") != titledWindow)
        throw Error("INVALID_ARGUMENT", "Wait for an element by name or automation_id, or for an owned window by title");

    for (auto key : {"name", "automation_id", "value_contains", "window_title"})
        if (wait.contains(key) && wait.at(key).get_ref<std::string const &>().empty())
            throw Error("INVALID_ARGUMENT", std::string("wait_for.") + key + " must not be empty");

    auto timeout = wait.value("timeout_ms", int64_t(3500));
    if (timeout < 100 || timeout > 10000)
        throw Error("INVALID_ARGUMENT", "wait_for.timeout_ms must be 100..10000");
}
} // namespace

Server::Server()
    : indicator_(state_), job_(CreateJobObjectW(nullptr, nullptr)), desktop_(state_, job_.value),
      capture_(state_, "capture", job_.value), uia_(state_, "uia", job_.value),
      launch_(state_, "launch", job_.value)
{
    check(bool(job_), "JOB_CREATE", "Cannot create worker job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    check(SetInformationJobObject(job_.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
          "JOB_CREATE", "Cannot set worker job limits");
}

Server::~Server()
{
    state_.stop();
    desktop_.release_input();
    capture_.reset();
    uia_.reset();
    launch_.reset();
    state_.quitting = true;
}

void Server::write(j::json const &message)
{
    std::lock_guard lock(output_mutex_);
    std::cout << message.dump() << '\n' << std::flush;
}

j::json Server::tools()
{
    // Describe all supported MCP tools and their arguments; takes no parameters.
    j::json list = j::json::array();
    auto add = [&](std::string name, std::string description, j::json props, j::json required,
                   bool readonly = false, bool destructive = true) {
        list.push_back({{"name", name},
                        {"description", description},
                        {"inputSchema",
                         {{"type", "object"},
                          {"properties", props},
                          {"required", required},
                          {"additionalProperties", false}}},
                        {"annotations",
                         {{"readOnlyHint", readonly},
                          {"destructiveHint", !readonly && destructive},
                          {"idempotentHint", readonly},
                          {"openWorldHint", false}}}});
    };

    j::json empty = j::json::object();
    auto s = property("string"), b = property("boolean"), n = property("number"), i = property("integer");
    j::json window = {{"window_id", s}};
    j::json observed = window;
    observed["observation_id"] = s;
    j::json coordinate = observed;
    coordinate["x"] = n;
    coordinate["y"] = n;

    j::json wait = {{"type", "object"},
                 {"description", "Wait after delivering the action. Returns a separate wait status. Desktop Control never retries the action."},
                 {"properties", {{"condition", string_enum({"element_present", "element_absent", "window_present", "window_closed"})},
                                  {"name", property("string", "Exact accessible element name.")},
                                  {"automation_id", property("string", "Exact UI Automation ID.")},
                                  {"value_contains", property("string", "Optional substring of the element value or text.")},
                                  {"window_title", property("string", "Exact title of a visible window owned by the action target.")},
                                  {"timeout_ms", {{"type", "integer"}, {"minimum", 100}, {"maximum", 10000}, {"default", 3500}}}}},
                 {"required", j::json::array({"condition"})},
                 {"additionalProperties", false}};
    // Keep the legacy snapshot defaults for calls that do not request a wait.
    auto follow_up = [&](j::json props) {
        props["wait_for"] = wait;
        props["include_screenshot"] = property("boolean", "Return a screenshot after the action. Default false with wait_for.");
        props["include_text"] = property("boolean", "Return UI Automation after the action. Default false with wait_for.");
        return props;
    };

    add("begin_task", "Request permission for this connection and show indicators before capture or automation. After an unsuccessful request, retry only when the user explicitly asks, using retry_consent=true.",
        {{"title", s},
         {"retry_consent", property("boolean", "Default false. Reopen the permission dialog after a failed request only on an explicit user request; never grants permission automatically.")}},
        j::json::array({"title"}), false, false);
    add("end_task", "Finish the task and remove control indicators.", empty, j::json::array(), false, false);
    add("list_apps", "List installed packaged apps and discoverable Win32 apps.", empty, j::json::array(), true);
    add("list_windows", "List visible Win32 and UWP windows. Choose exactly one window_id.", empty,
        j::json::array(), true);
    add("launch_app", "Launch an absolute .exe path or packaged AUMID; requires begin_task.",
        {{"app_id", s}, {"arguments", {{"type", "array"}, {"items", s}}}}, j::json::array({"app_id"}));
    add("close_window", "Request normal close; save dialogs are not dismissed.", follow_up(window),
        j::json::array({"window_id"}));

    auto activate = window;
    activate["foreground_prompt"] = property("boolean", "Deprecated compatibility argument; never opens a per-window permission dialog.");
    activate["cursor_fallback"] = property("boolean", "Default true: if Windows denies normal activation, click a verified title-bar point.");
    activate["observation_id"] = s;
    activate["x"] = n;
    activate["y"] = n;
    add("activate_window", "Activate normally, then use the cursor on the title bar if needed. For custom windows with no safe title bar, provide x/y and observation_id from a fresh screenshot. No additional permission dialogs.", activate,
        j::json::array({"window_id"}));

    auto observeProps = window;
    observeProps["include_screenshot"] = b;
    observeProps["include_text"] = b;
    observeProps["backend"] = string_enum({"auto", "warp"});
    add("observe",
        "Observe a selected window. Screenshot defaults to true; UIA to false. Returns fresh observation_id.",
        observeProps, j::json::array({"window_id"}), true);

    auto locator = window;
    locator["name"] = property("string", "Exact UIA name.");
    locator["automation_id"] = property("string", "Exact UIA AutomationId.");
    locator["control_type"] = property("integer", "UIA ControlType ID, e.g. 50000 for Button.");
    add("find_element", "Find exactly one UIA descendant by one or more exact filters. The returned element_id "
        "re-runs the locator on each use within this window and task.", locator, j::json::array({"window_id"}), true);
    list.back()["inputSchema"]["minProperties"] = 2;
    auto target = window;
    target["element_id"] = s;
    add("get_element", "Read current properties of one UIA element from find_element or observe.", target,
        j::json::array({"window_id", "element_id"}), true);

    auto action = observed;
    action["element_id"] = s;
    action["action"] =
        string_enum({"invoke", "set_value", "toggle", "select", "expand", "collapse", "scroll"});
    action["value"] = s;
    action["horizontal"] = i;
    action["vertical"] = i;
    add("element_action",
        "Use a UIA element_id from observe or find_element. Omit observation_id for reusable IDs and no default snapshot. Verify the result.",
        follow_up(action), j::json::array({"window_id", "element_id", "action"}));

    auto click = coordinate;
    click["button"] = string_enum({"left", "right", "middle"});
    click["count"] = i;
    add("click", "Click screenshot pixel coordinates; requires a valid observation and unobstructed target.",
        follow_up(click), j::json::array({"window_id", "observation_id", "x", "y"}));
    auto scroll = coordinate;
    scroll["vertical"] = i;
    scroll["horizontal"] = i;
    add("scroll", "Scroll at image coordinates. Wheel deltas are Windows units: 120 per notch.", follow_up(scroll),
        j::json::array({"window_id", "observation_id", "x", "y"}));
    auto drag = observed;
    drag["points"] = {{"type", "array"},
                      {"items",
                       {{"type", "object"},
                        {"properties", {{"x", n}, {"y", n}}},
                        {"required", j::json::array({"x", "y"})},
                        {"additionalProperties", false}}}};
    drag["duration_ms"] = i;
    add("drag", "Drag through 2..1000 image points, for at most 5000 ms.", follow_up(drag),
        j::json::array({"window_id", "observation_id", "points"}));

    auto keys = window;
    keys["key"] = s;
    keys["keys"] = {{"type", "array"}, {"items", s}};
    add("press_key", "Send a chord such as Ctrl+S, or an array of key names. Target must have focus.", follow_up(keys),
        j::json::array({"window_id"}));

    auto text = window;
    text["text"] = s;
    add("type_text", "Enter Unicode by sending individual keystrokes to the focused target. Use paste_text for longer text.", follow_up(text),
        j::json::array({"window_id", "text"}));

    auto paste = window;
    paste["text"] = property("string", "Optional text to paste through a temporary Unicode clipboard entry. Omit to use the current clipboard.");
    add("paste_text", "Paste into the focused target using Ctrl+V. With text, first stage it and restore the preceding clipboard if still owned by Desktop Control.",
        follow_up(paste), j::json::array({"window_id"}));

    add("report_agent_status",
        "Explicitly report thinking or screenshot analysis, valid for 30 seconds. Never inferred from "
        "inactivity.",
        {{"task_id", s},
         {"phase", string_enum({"thinking", "processing_screenshot"})},
         {"observation_id", s}},
        j::json::array({"task_id", "phase"}), false, false);
    add("stop", "Immediately pause and cancel automation.", empty, j::json::array(), false, false);
    add("resume", "Explicitly resume a paused task after checking its indicator.", empty, j::json::array(), false, false);
    add("diagnostics", "Return engine, session and task state without screenshots or typed text.", empty,
        j::json::array(), true);
    return list;
}

j::json Server::observe(j::json const &args)
{
    state_.require_active();
    auto w = desktop_.resolve(args.at("window_id"));
    state_.set_target(w);

    bool screenshot = args.value("include_screenshot", true), text = args.value("include_text", false);
    if (!screenshot && !text)
        throw Error("EMPTY_OBSERVATION", "Request a screenshot, UIA, or both");
    if (!IsWindowVisible(w.hwnd) || IsIconic(w.hwnd))
        throw Error("WINDOW_UNAVAILABLE", "Target is hidden or minimized");

    auto geometry = window_rect(w.hwnd);
    auto id = uuid();
    SYSTEMTIME utc{};
    GetSystemTime(&utc);
    char observedAt[40]{};
    std::snprintf(observedAt, sizeof(observedAt), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", utc.wYear,
                  utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond, utc.wMilliseconds);

    j::json result = {
        {"window_id", w.id},
        {"observation_id", id},
        {"observed_at_utc", observedAt},
        {"geometry", rect_json(geometry)},
        {"dpi", GetDpiForWindow(w.hwnd)},
        {"coordinate_mapping_valid", false},
        {"image_to_screen", nullptr},
        {"steady_ms",
         std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()}};

    if (screenshot)
    {
        auto image = capture_.call({{"operation", "observe"},
                                    {"hwnd", reinterpret_cast<uint64_t>(w.hwnd)},
                                    {"warp", args.value("backend", "auto") == "warp"}});
        auto after = window_rect(w.hwnd);
        if (rect_json(after) != rect_json(geometry))
            throw Error("GEOMETRY_CHANGED", "Window moved during capture; observe again");
        result["coordinate_mapping_valid"] = image["width"] == geometry.right - geometry.left &&
                                             image["height"] == geometry.bottom - geometry.top;
        if (result["coordinate_mapping_valid"].get<bool>())
            result["image_to_screen"] = {{"scale_x", 1},
                                         {"scale_y", 1},
                                         {"offset_x", geometry.left},
                                         {"offset_y", geometry.top},
                                         {"units", "physical_pixels"}};
        result["image"] = image;
    }

    if (text)
        result["accessibility"] = uia_.call(
            {{"operation", "observe"}, {"hwnd", reinterpret_cast<uint64_t>(w.hwnd)}, {"observation_id", id}, {"window_id", w.id}});
    {
        std::lock_guard lock(state_.mutex);
        result["blocked_regions"] = j::json::array();
        if (state_.overlays.contains("panel"))
            result["blocked_regions"].push_back(state_.overlays["panel"]);
    }

    desktop_.remember(result);
    state_.set_phase("waiting_ai");
    return result;
}

// Probe the requested result without sending input or capturing screenshots between probes.
j::json Server::wait_after_action(Window const &target, j::json const &wait, uint64_t generation)
{
    auto started = Clock::now();
    auto deadline = started + std::chrono::milliseconds(wait.value("timeout_ms", 3500));
    auto condition = wait.at("condition").get<std::string>();
    auto result = [&](char const *status) {
        return j::json{{"condition", condition}, {"status", status},
                    {"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()}};
    };

    auto name = wait.value("name", "");
    auto automationId = wait.value("automation_id", "");
    auto wantedValue = wait.value("value_contains", "");
    bool conclusiveProbe = false;
    std::string lastError;

    while (Clock::now() < deadline)
    {
        if (state_.cancelled(generation))
            return result("cancelled");
        try
        {
            desktop_.resolve(target.id);
            if (condition == "window_closed")
                conclusiveProbe = true;
            else if (condition == "window_present")
            {
                auto matches = desktop_.owned_windows(target, wait.at("window_title"));
                if (matches.size() == 1)
                {
                    auto found = result("matched");
                    found["window_id"] = matches.front().at("window_id");
                    return found;
                }
                conclusiveProbe = true;
            }
            else
            {
                auto budget = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
                if (budget < 30)
                    break;
                auto tree = uia_.call({{"operation", "observe"}, {"hwnd", reinterpret_cast<uint64_t>(target.hwnd)},
                                       {"observation_id", uuid()}, {"timeout_ms", budget - 20}},
                                      static_cast<unsigned>(budget), false, true);
                bool found = std::any_of(tree["elements"].begin(), tree["elements"].end(), [&](auto const &element) {
                    return (name.empty() || element.value("name", "") == name) &&
                           (automationId.empty() || element.value("automation_id", "") == automationId) &&
                           (wantedValue.empty() ||
                            element.value("value", "").find(wantedValue) != std::string::npos ||
                            element.value("text", "").find(wantedValue) != std::string::npos);
                });
                bool complete = !tree.value("truncated", true);
                if ((condition == "element_present" && found) ||
                    (condition == "element_absent" && !found && complete))
                    return result("matched");
                conclusiveProbe = complete || found;
            }
        }
        catch (Error const &error)
        {
            if (error.code == "CANCELLED" || state_.cancelled(generation))
                return result("cancelled");
            if (error.code == "UNKNOWN_WINDOW" || error.code == "WINDOW_GONE")
                return result(condition == "window_closed" ? "matched" : "target_closed");
            lastError = error.code;
            conclusiveProbe = false;
        }

        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining > 0)
            Sleep(static_cast<DWORD>(std::min<int64_t>(remaining, 80)));
    }

    auto final = result(conclusiveProbe ? "timed_out" : "unavailable");
    if (!conclusiveProbe && !lastError.empty())
        final["error_code"] = lastError;
    return final;
}

j::json Server::invoke(std::string const &name, j::json const &args)
{
    // Dispatch a validated tool call; name selects the tool and args contains its schema-checked inputs.
    if (name == "diagnostics")
        return diagnostic();
    if (name == "list_windows")
        return {{"windows", desktop_.list_windows()}};
    if (name == "list_apps")
        return {{"apps", desktop_.list_apps()}};

    if (name == "begin_task")
    {
        if (!os_version().value("supported", false))
            throw Error("OS_UNSUPPORTED", "Windows 10 22H2 or Windows 11 workstation is required");
        if (!input_desktop_available())
            throw Error("DESKTOP_UNAVAILABLE", "An unlocked interactive desktop is required");
        auto title = args.at("title").get<std::string>();
        if (title.empty() || title.size() > 480 || title.find_first_of("\r\n\t") != std::string::npos)
            throw Error("INVALID_TITLE", "Use a one-line title of 1..480 UTF-8 bytes");
        {
            std::lock_guard lock(state_.mutex);
            if (state_.active)
                throw Error("TASK_ACTIVE", "End the current task first");
            state_.title = title;
            state_.task_id = uuid();
            state_.target = nullptr;
            state_.target_pid = 0;
            state_.target_created = 0;
        }

        request_session_permission(state_, job_.value, args.value("retry_consent", false));
        uia_.reset();
        indicator_.start();
        state_.set_phase("waiting_ai");
        return state_.status();
    }

    if (name == "stop")
    {
        state_.stop();
        desktop_.release_input();
        desktop_.invalidate();
        return state_.status();
    }

    if (name == "resume")
    {
        if (!input_desktop_available())
            throw Error("DESKTOP_UNAVAILABLE", "Interactive desktop is unavailable");
        {
            std::lock_guard lock(state_.mutex);
            if (!state_.active)
                throw Error("TASK_REQUIRED", "No task to resume");
            if (!state_.ready || state_.indicator_failed)
                throw Error("INDICATOR_UNAVAILABLE", "Indicator is unavailable");
            state_.paused = false;
            state_.phase = "waiting_ai";
            state_.client_phase.clear();
        }
        return state_.status();
    }

    if (name == "end_task")
    {
        desktop_.release_input();
        desktop_.invalidate();
        capture_.reset();
        uia_.reset();
        launch_.reset();
        indicator_.finish();
        return state_.status();
    }

    state_.require_active();
    if (name == "report_agent_status")
    {
        auto phase = args.at("phase").get<std::string>();
        if (phase == "processing_screenshot")
        {
            if (!args.contains("observation_id") || !desktop_.image_snapshot(args.at("observation_id")))
                throw Error("OBSERVATION_REQUIRED",
                            "Screenshot analysis needs a current image observation_id");
            std::lock_guard lock(state_.mutex);
            if (state_.task_id != args.at("task_id").get<std::string>())
                throw Error("UNKNOWN_TASK", "Task id does not match");
        }
        else
        {
            std::lock_guard lock(state_.mutex);
            if (state_.task_id != args.at("task_id").get<std::string>())
                throw Error("UNKNOWN_TASK", "Task id does not match");
        }
        std::lock_guard lock(state_.mutex);
        state_.phase = "waiting_ai";
        state_.client_phase = phase;
        state_.client_until = Clock::now() + std::chrono::seconds(30);
        return {{"accepted", true}, {"phase", phase}, {"ttl_seconds", 30}};
    }

    if (name == "observe")
        return observe(args);

    if (name == "find_element" || name == "get_element")
    {
        if (name == "find_element")
        {
            for (auto key : {"name", "automation_id"})
                if (args.contains(key) && (args.at(key) == "" || args.at(key).get_ref<const std::string &>().size() > 4096))
                    throw Error("INVALID_ARGUMENT", "Locator strings must be 1..4096 bytes");
            if (args.contains("control_type") && (args.at("control_type") < 1 || args.at("control_type") > LONG_MAX))
                throw Error("INVALID_ARGUMENT", "Invalid UIA control_type");
        }

        auto w = desktop_.resolve(args.at("window_id"));
        if (!IsWindowVisible(w.hwnd) || IsIconic(w.hwnd))
            throw Error("WINDOW_UNAVAILABLE", "Target is hidden or minimized");
        state_.set_target(w);
        state_.set_phase("reading_uia");
        auto request = args;
        request["operation"] = name == "find_element" ? "find" : "get";
        request["hwnd"] = reinterpret_cast<uint64_t>(w.hwnd);
        auto result = uia_.call(request);
        state_.set_phase("waiting_ai");
        return result;
    }

    if (name == "launch_app")
    {
        auto result = desktop_.launch(args, launch_);
        desktop_.invalidate();
        state_.set_phase("waiting_ai");
        return result;
    }

    bool waiting = args.contains("wait_for");
    Window waitTarget;
    auto waitGeneration = state_.cancellation.load();
    if (waiting)
    {
        validate_wait(args.at("wait_for"));
        waitTarget = desktop_.resolve(args.at("window_id"));
    }

    j::json result;
    if (name == "element_action")
    {
        if (args.at("action") == "set_value" && !args.contains("value"))
            throw Error("INVALID_ARGUMENT", "set_value requires value");
        if (args.at("action") == "scroll")
            for (auto key : {"horizontal", "vertical"})
                if (args.contains(key) && (args[key].get<int>() < 0 || args[key].get<int>() > 4))
                    throw Error("INVALID_ARGUMENT", "UIA ScrollAmount must be 0..4");

        j::json obs;
        if (args.contains("observation_id"))
        {
            obs = desktop_.observation(args);
            if (!obs.contains("accessibility"))
                throw Error("UIA_REQUIRED", "Observe with include_text=true first");
        }

        auto w = desktop_.resolve(args.at("window_id"));
        if (!IsWindowVisible(w.hwnd) || IsIconic(w.hwnd))
            throw Error("WINDOW_UNAVAILABLE", "Target is hidden or minimized");
        state_.set_target(w);
        std::string description = localize("action_" + args.at("action").get<std::string>(),
                                           state_.status().value("language", "en") == "ru");
        if (!obs.is_null())
        {
            for (auto const &element : obs["accessibility"]["elements"])
                if (element["element_id"] == args.at("element_id"))
                {
                    auto label = wide(element.value("name", ""));
                    label.erase(std::remove_if(label.begin(), label.end(), [](wchar_t c) { return c < 32; }),
                                label.end());
                    if (label.size() > 80)
                        label.resize(80);
                    if (!label.empty() && label.back() >= 0xd800 && label.back() <= 0xdbff)
                        label.pop_back();
                    if (!label.empty())
                        description += " — " + utf8(label);
                    break;
                }
        }

        state_.set_phase("element_action", description);
        auto request = args;
        request["operation"] = "action";
        request["hwnd"] = reinterpret_cast<uint64_t>(w.hwnd);
        result = uia_.call(request, 5000, true);
        desktop_.invalidate();
    }
    else
        result = desktop_.act(name, args);

    if (name == "close_window" && !waiting && !args.contains("include_screenshot") && !args.contains("include_text"))
    {
        result["windows"] = desktop_.list_windows();
        state_.set_phase("waiting_ai");
        return result;
    }

    state_.set_phase("verifying");
    auto observationWindow = args.at("window_id").get<std::string>();
    bool focusOnly = result.value("focus_only", false);
    bool snapshot = !waiting && (name != "element_action" || args.contains("observation_id"));
    bool includeScreenshot = args.value("include_screenshot", snapshot);
    bool includeText = args.value("include_text", snapshot &&
                                 (name == "element_action" || name == "type_text" || name == "paste_text"));

    if (waiting && !focusOnly)
    {
        auto waitResult = wait_after_action(waitTarget, args.at("wait_for"), waitGeneration);
        auto status = waitResult.at("status").get<std::string>();
        auto condition = waitResult.at("condition").get<std::string>();
        if (status == "matched" && condition == "window_present")
            observationWindow = waitResult.at("window_id").get<std::string>();
        if (status == "cancelled" || status == "target_closed" ||
            (status == "matched" && condition == "window_closed"))
            includeScreenshot = includeText = false;
        result["wait"] = std::move(waitResult);
    }
    else
    {
        if (name != "element_action" || focusOnly || includeScreenshot || includeText)
            Sleep(100);
        if (focusOnly && !includeScreenshot && !includeText)
            includeScreenshot = true;
    }

    if (!includeScreenshot && !includeText)
    {
        state_.set_phase("waiting_ai");
        return result;
    }

    try
    {
        auto fresh = observe({{"window_id", observationWindow},
                              {"include_screenshot", includeScreenshot}, {"include_text", includeText}});
        result["observation"] = fresh;
    }
    catch (Error const &e)
    {
        result["outcome"] = "delivered_observation_failed";
        result["observation_error"] = {{"code", e.code}, {"message", e.what()}};
        state_.set_phase("waiting_ai");
    }

    return result;
}

void Server::set_timeout(unsigned seconds)
{
    // Set startup timeout; seconds must be within 1..86400 and is converted to milliseconds.
    if (seconds < 1 || seconds > 86400)
        throw std::invalid_argument("Timeout must be from 1 to 86400 seconds");
    state_.timeout_override_ms = seconds * 1000;
}

j::json Server::diagnostic()
{
    // Report capabilities and effective wait budgets; takes no parameters.
    DWORD session{};
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return {{"version", "0.1.4"},      {"protocol_version", "2025-11-25"},
            {"architecture", "x64"},   {"os", os_version()},
            {"session_id", session},   {"interactive_desktop", input_desktop_available()},
            {"foreground_permission", foreground_information()},
            {"timeouts", {{"override_ms", state_.timeout_override_ms ? j::json(state_.timeout_override_ms) : j::json(nullptr)},
                          {"worker_ms", state_.timeout_ms(5000)},
                          {"observation_ms", state_.timeout_ms(60000)},
                          {"capture_frame_ms", state_.timeout_ms(2000)},
                          {"uia_scan_ms", state_.timeout_ms(3000)},
                          {"launch_ms", state_.timeout_ms(15000)},
                          {"session_consent_ms", state_.timeout_ms(45000)},
                          {"foreground_prompt_ms", state_.timeout_ms(15000)},
                          {"indicator_ms", state_.timeout_ms(5000)},
                          {"title_bar_search_ms", state_.timeout_ms(800)}}},
            {"state", state_.status()}};
}

j::json Server::worker_recovery_test()
{
    j::json results = j::json::array();
    for (auto *worker : {&capture_, &uia_, &launch_})
    {
        auto start = Clock::now();
        bool timeout = false;
        try
        {
            worker->call({{"operation", "test_hang"}, {"hwnd", uint64_t(0)}}, 5000);
        }
        catch (Error const &e)
        {
            timeout = e.code == "WORKER_TIMEOUT";
        }
        if (!timeout)
            throw Error("TEST_FAILED", "Worker watchdog did not fire");
        bool recovered = false;
        try
        {
            worker->call({{"operation", "observe"},
                          {"hwnd", uint64_t(0)},
                          {"observation_id", "test"},
                          {"app_id", "C:\\nonexistent-desktop-control-test.exe"}},
                         5000);
        }
        catch (Error const &e)
        {
            recovered = e.code == "CAPTURE_TARGET" || e.code == "WINDOW_GONE" || e.code == "INVALID_APP";
        }
        if (!recovered)
            throw Error("TEST_FAILED", "Worker did not recover after termination");
        results.push_back(
            {{"timeout", true},
             {"recovered", true},
             {"elapsed_ms", std::chrono::duration<double, std::milli>(Clock::now() - start).count()}});
    }
    return {{"result", "PASS"}, {"workers", results}};
}

void Server::set_language(std::string const &language)
{
    if (language != "en" && language != "ru")
        throw Error("INVALID_LANGUAGE", "Use en or ru");
    std::lock_guard lock(state_.mutex);
    state_.russian = language == "ru";
}

void Server::reader()
{
    std::string line;
    while (std::getline(std::cin, line))
    {
        if (line.size() > 1024 * 1024)
        {
            write({{"jsonrpc", "2.0"},
                   {"id", nullptr},
                   {"error", {{"code", -32600}, {"message", "Request exceeds 1 MiB"}}}});
            continue;
        }
        j::json message;
        try
        {
            message = j::json::parse(line);
        }
        catch (...)
        {
            write({{"jsonrpc", "2.0"},
                   {"id", nullptr},
                   {"error", {{"code", -32700}, {"message", "Invalid JSON"}}}});
            continue;
        }
        if (!message.is_object() || !message.contains("jsonrpc") || !message["jsonrpc"].is_string() ||
            message["jsonrpc"] != "2.0" || !message.contains("method") || !message["method"].is_string())
        {
            write({{"jsonrpc", "2.0"},
                   {"id", message.is_object() ? message.value("id", j::json(nullptr)) : j::json(nullptr)},
                   {"error", {{"code", -32600}, {"message", "Invalid JSON-RPC request"}}}});
            continue;
        }
        if (message.contains("params") && !message["params"].is_object())
        {
            write({{"jsonrpc", "2.0"},
                   {"id", message.value("id", j::json(nullptr))},
                   {"error", {{"code", -32602}, {"message", "params must be an object"}}}});
            continue;
        }
        if (message["method"] == "notifications/cancelled")
        {
            auto id = message.value("params", j::json::object()).value("requestId", j::json(nullptr));
            std::lock_guard lock(current_mutex_);
            if (current_request_ == id.dump())
                ++state_.cancellation;
            continue;
        }
        if (message["method"] == "tools/call" &&
            message.value("params", j::json::object()).value("name", j::json(nullptr)) == "stop" &&
            message.value("params", j::json::object()).value("arguments", j::json::object()).is_object() &&
            message.value("params", j::json::object()).value("arguments", j::json::object()).empty())
        {
            state_.stop();
            desktop_
                .release_input(); /* The queued call sends the response after the current action unwinds. */
        }
        {
            std::lock_guard lock(queue_mutex_);
            queue_.push_back(std::move(message));
        }
        queue_ready_.notify_one();
    }
    state_.stop();
    desktop_.release_input();
    {
        std::lock_guard lock(queue_mutex_);
        eof_ = true;
        queue_.clear();
    }
    queue_ready_.notify_all();
}

int Server::run()
{
    std::thread input([this] { reader(); });
    for (;;)
    {
        j::json request;
        {
            std::unique_lock lock(queue_mutex_);
            queue_ready_.wait(lock, [&] { return !queue_.empty() || eof_; });
            if (queue_.empty() && eof_)
                break;
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        auto method = request["method"].get<std::string>();
        auto id = request.value("id", j::json(nullptr));
        if (method == "notifications/initialized")
            continue;
        if (!request.contains("id"))
            continue;
        {
            std::lock_guard lock(current_mutex_);
            current_request_ = id.dump();
        }
        auto started = Clock::now();
        try
        {
            j::json result;
            if (method == "initialize")
            {
                auto requested = request.value("params", j::json::object()).value("protocolVersion", "");
                result = {{"protocolVersion", "2025-11-25"},
                          {"capabilities", {{"tools", {{"listChanged", false}}}}},
                          {"serverInfo", {{"name", "desktop-control"}, {"version", "0.1.4"}}},
                          {"instructions",
                           "Call begin_task before observation or actions. Verify actions with get_element, "
                           "wait_for or observe. Use stop to pause. Never infer thinking from inactivity."}};
                initialized_ = true;
                (void)requested;
            }
            else if (method == "ping")
                result = j::json::object();
            else if (!initialized_)
                throw Error("NOT_INITIALIZED", "Initialize MCP first");
            else if (method == "tools/list")
            {
                auto catalog = tools();
                describe_outputs(catalog);
                result = {{"tools", std::move(catalog)}};
            }
            else if (method == "tools/call")
            {
                auto params = request.value("params", j::json::object());
                auto name = params.at("name").get<std::string>();
                auto args = params.value("arguments", j::json::object());
                auto definitions = tools();
                auto definition = std::find_if(definitions.begin(), definitions.end(),
                                               [&](auto const &d) { return d["name"] == name; });
                if (definition == definitions.end())
                    throw Error("UNKNOWN_TOOL", "Unknown tool: " + name);
                validate((*definition)["inputSchema"], args);
                auto data = invoke(name, args);
                j::json content = j::json::array();
                auto addImage = [&](j::json &object) {
                    if (object.contains("image"))
                    {
                        auto &image = object["image"];
                        content.push_back(
                            {{"type", "image"}, {"mimeType", "image/png"}, {"data", image.at("base64")}});
                        image.erase("base64");
                    }
                };
                addImage(data);
                if (data.contains("observation"))
                    addImage(data["observation"]);
                content.push_back({{"type", "text"}, {"text", data.dump()}});
                result = {{"content", content}, {"structuredContent", data}, {"isError", false}};
            }
            else
            {
                write({{"jsonrpc", "2.0"},
                       {"id", id},
                       {"error", {{"code", -32601}, {"message", "Method not found"}}}});
                continue;
            }
            write({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
        }
        catch (Error const &e)
        {
            desktop_.release_input();
            if (e.unknown)
                desktop_.invalidate();
            state_.set_phase("error", e.code);
            auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            if (method == "tools/call")
                write({{"jsonrpc", "2.0"}, {"id", id}, {"result", error_content(e, elapsed)}});
            else
                write({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32600}, {"message", e.what()}}}});
        }
        catch (winrt::hresult_error const &e)
        {
            desktop_.release_input();
            Error err("HRESULT", winrt::to_string(e.message()), "coordinator", e.code().value);
            if (method == "tools/call")
                write(
                    {{"jsonrpc", "2.0"},
                     {"id", id},
                     {"result",
                      error_content(
                          err, std::chrono::duration<double, std::milli>(Clock::now() - started).count())}});
            else
                write(
                    {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32603}, {"message", err.what()}}}});
        }
        catch (std::exception const &e)
        {
            desktop_.release_input();
            if (method == "tools/call")
            {
                Error err("INVALID_ARGUMENT", e.what());
                write(
                    {{"jsonrpc", "2.0"},
                     {"id", id},
                     {"result",
                      error_content(
                          err, std::chrono::duration<double, std::milli>(Clock::now() - started).count())}});
            }
            else
                write({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32602}, {"message", e.what()}}}});
        }
        {
            std::lock_guard lock(current_mutex_);
            current_request_.clear();
        }
    }
    input.join();
    bool visible = false;
    bool active = false;
    {
        std::lock_guard lock(state_.mutex);
        visible = state_.active || state_.finish;
        active = state_.active;
    }
    if (active)
    {
        indicator_.finish();
        std::lock_guard lock(state_.mutex);
        state_.phase = "disconnected";
    }
    if (visible)
        Sleep(2100);
    return 0;
}
} // namespace dc
