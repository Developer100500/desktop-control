#pragma once
#include <windows.h>
#include "json.hpp"
#include <appmodel.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <dwmapi.h>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <objbase.h>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <winrt/base.h>
namespace dc
{
// Use the nlohmann JSON namespace for protocol payloads.
namespace j = nlohmann;

// Use a monotonic clock for deadlines and elapsed times.
using Clock = std::chrono::steady_clock;

// Own a Windows handle and close it on destruction.
struct Handle
{
    HANDLE value{};

    // Construct an empty handle.
    Handle() = default;

    // Take ownership of h.
    explicit Handle(HANDLE h) : value(h)
    {
    }

    // Close the owned handle.
    ~Handle()
    {
        reset();
    }

    // Disallow copying an owned handle.
    Handle(Handle const &) = delete;
    Handle &operator=(Handle const &) = delete;

    // Transfer the handle from h and leave h empty.
    Handle(Handle &&h) noexcept : value(std::exchange(h.value, nullptr))
    {
    }

    // Close the current handle and transfer ownership from h.
    Handle &operator=(Handle &&h) noexcept
    {
        if (this != &h)
        {
            reset();
            value = std::exchange(h.value, nullptr);
        }
        return *this;
    }

    // Close the current handle and take ownership of h, if supplied.
    void reset(HANDLE h = nullptr)
    {
        if (value && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
        value = h;
    }

    // Test whether the handle is valid.
    explicit operator bool() const
    {
        return value && value != INVALID_HANDLE_VALUE;
    }
};

// Carry an error code and context for a failed operation.
struct Error : std::runtime_error
{
    std::string code, stage;
    long hresult{};
    bool unknown{};

    // Use c as the code, message as the description, s as the stage, hr as the HRESULT, and u to mark an
    // uncertain outcome.
    Error(std::string c, std::string message, std::string s = "", long hr = 0, bool u = false)
        : std::runtime_error(message), code(std::move(c)), stage(std::move(s)), hresult(hr), unknown(u)
    {
    }
};

// Convert a UTF-8 string to UTF-16.
std::wstring wide(std::string const &);

// Convert a UTF-16 string to UTF-8.
std::string utf8(std::wstring const &);

// Generate a GUID and return its string representation.
std::string uuid();

// Encode the supplied bytes as Base64.
std::string base64(std::vector<uint8_t> const &);

// Return the current executable's path.
std::wstring executable();

// Convert a Windows rectangle to x, y, width, and height.
j::json rect_json(RECT);

// Return the screen bounds for the given window.
RECT window_rect(HWND);

// Throw with the supplied code and message if the condition fails, using the last Win32 error.
void check(bool, std::string const &, std::string const &);

// Send the current worker phase to the coordinator.
void worker_event(std::string const &);

// Invalidate registrations for the destroyed window handle.
void note_window_destroyed(HWND);

// Report the Windows build and whether the OS is supported.
j::json os_version();

// Check whether the interactive default desktop is accessible.
bool input_desktop_available();

// Check the target window's process integrity and treat query failures as elevated.
bool elevated(HWND);

// Return the process creation time for the given PID, or zero on failure.
uint64_t process_created(DWORD);

// Look up the supplied string key in Russian or English.
std::string localize(std::string const &, bool russian);

// Forward declaration for task methods that receive a window.
struct Window;

// Track the active task, session consent, and cancellation.
struct State
{
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool active = false, paused = false, ready = false, indicator_failed = false, finish = false;
    bool russian = false;
    unsigned timeout_override_ms = 0;

    // Use the configured timeout override or the fallback budget in milliseconds.
    unsigned timeout_ms(unsigned fallback) const
    {
        return timeout_override_ms ? timeout_override_ms : fallback;
    }

    bool session_authorized = false;
    bool session_consent_requested = false;

    HWND target{};
    DWORD target_pid{};
    uint64_t target_created{};
    j::json overlays = j::json::object();

    std::string task_id, title, phase = "idle", detail, error;
    Clock::time_point client_until{};
    std::string client_phase;

    std::atomic<bool> quitting{false};
    std::atomic<uint64_t> cancellation{0};

    // Set phase p and optional detail d, and notify waiters.
    void set_phase(std::string p, std::string d = "");

    // Cancel in-flight work and pause the active task.
    void stop();

    // Set the task target from the supplied window.
    void set_target(Window const &);

    // Require an active task with a working indicator and interactive desktop.
    void require_active() const;

    // Check if the operation's generation was cancelled or the server is quitting.
    bool cancelled(uint64_t generation) const;

    // Return a locked snapshot of task and consent state.
    j::json status() const;
};

// Manage the visible desktop overlays on their own thread.
class Indicator
{
    State &state_;
    std::thread thread_;

    // Run the indicator thread's Windows message loop.
    void loop();

  public:
    // Bind task state s and start the indicator thread.
    explicit Indicator(State &s);

    // Finish the indicator thread and release its resources.
    ~Indicator();

    // Start displaying the task indicator and wait for it to be ready.
    void start();

    // Mark the task complete and cancel in-flight operations.
    void finish();
};

// Manage a subprocess and its JSON request and response pipes.
class Worker
{
    State &state_;
    std::string mode_, buffer_;
    Handle process_, write_, read_;
    HANDLE job_;

    // Start the configured worker mode with redirected pipes.
    void spawn();

  public:
    // Bind task state s, the subprocess mode, and its Windows job.
    Worker(State &s, std::string mode, HANDLE job) : state_(s), mode_(std::move(mode)), job_(job)
    {
    }

    // Stop the worker and release its resources.
    ~Worker()
    {
        reset();
    }

    // Stop the worker and clear its pipes and buffered output.
    void reset();

    // Send request with a timeout in ms. mutation marks possible side effects, and fixed_timeout bypasses
    // the global override.
    j::json call(j::json request, unsigned timeout = 5000, bool mutation = false, bool fixed_timeout = false);
};

// Store the identity of a registered native window and its application.
struct Window
{
    HWND hwnd{};
    DWORD pid{};
    uint64_t created{};
    std::string id;
    DWORD app_pid{};
    uint64_t app_created{};
    std::string aumid;
};

// Report the server identity and foreground permission parameters.
j::json foreground_information();

// Use state and job to request foreground permission for the supplied window.
void request_foreground_permission(State &, HANDLE job, Window const &);

// Use state and job to request session permission. retry_consent allows an explicit retry.
void request_session_permission(State &, HANDLE job, bool retry_consent = false);

// Resolve window identities and coordinate observations and input.
class Desktop
{
    State &state_;
    HANDLE job_;
    std::map<std::string, Window> windows_;
    std::map<std::string, j::json> observations_;
    std::set<WORD> pressed_keys_, pressed_unicode_;
    std::set<DWORD> pressed_buttons_;
    std::mutex input_mutex_;

    // Activate the supplied window. cursor allows a fallback click, and activation may supply observed
    // coordinates.
    j::json focus(Window const &, bool cursor = true, j::json const &activation = j::json::object());

    // Inject the supplied input events and track events owned by the server.
    void send(std::vector<INPUT> const &);

    // Resolve image coordinates from the arguments to a point on the supplied window.
    POINT point(j::json const &, Window const &);

  public:
    // Bind desktop operations to task state s and its Windows job.
    explicit Desktop(State &s, HANDLE job) : state_(s), job_(job)
    {
    }

    // List visible windows and refresh their registered identities.
    j::json list_windows();

    // Find visible windows owned by the supplied window with the specified title.
    j::json owned_windows(Window const &, std::string const &);

    // List discoverable packaged and Win32 applications.
    j::json list_apps();

    // Resolve the supplied window ID and validate its current identity.
    Window resolve(std::string const &);

    // Launch the application described by the arguments through the supplied worker.
    j::json launch(j::json const &, Worker &);

    // Perform the named desktop action with its supplied arguments.
    j::json act(std::string const &, j::json const &);

    // Release keys and buttons pressed by the server.
    void release_input();

    // Discard cached observations.
    void invalidate();

    // Save observation metadata for later validation.
    void remember(j::json const &);

    // Retrieve and validate the observation identified by the arguments.
    j::json observation(j::json const &);

    // Return metadata for the supplied registered window.
    j::json describe(Window const &);

    // Check whether the supplied observation ID refers to a valid image.
    bool image_snapshot(std::string const &);
};

// Coordinate the MCP session, Windows input, capture, and UI Automation.
class Server
{
    State state_;
    Indicator indicator_;
    Handle job_;
    Desktop desktop_;
    Worker capture_, uia_, launch_;
    std::mutex output_mutex_, queue_mutex_;
    std::condition_variable queue_ready_;
    std::deque<j::json> queue_;
    bool eof_ = false, initialized_ = false;
    std::string current_request_;
    std::mutex current_mutex_;

    // Serialize the supplied JSON-RPC message to standard output.
    void write(j::json const &);

    // Read requests from standard input and handle urgent cancellation.
    void reader();

    // Run the named MCP tool with the supplied arguments.
    j::json invoke(std::string const &, j::json const &);

    // Capture a screenshot, UIA data, or both for the window in the arguments.
    j::json observe(j::json const &);

    // Check the supplied condition on the target window until it matches, times out, or the generation is
    // cancelled.
    j::json wait_after_action(Window const &, j::json const &, uint64_t);

    // Describe the tools and their input contracts.
    j::json tools();

  public:
    // Initialize the task coordinator and worker job.
    Server();

    // Stop the task and release worker and input resources.
    ~Server();

    // Process requests and produce MCP responses until the session ends.
    int run();

    // Report server capabilities, timeouts, and current task state.
    j::json diagnostic();

    // Exercise the worker watchdog and report whether workers recover.
    j::json worker_recovery_test();

    // Set the interface language from the supplied language code.
    void set_language(std::string const &);

    // Set the startup timeout override in seconds.
    void set_timeout(unsigned seconds);
};

// Launch the application identified by the worker request.
j::json launch_request(j::json const &);

// Capture the window identified by the worker request.
j::json capture_request(j::json const &);

// Dispatch the UI Automation operation described in the worker request.
j::json uia_request(j::json const &);

// Run the subprocess request loop for the supplied worker mode.
int worker_main(std::string const &);

// Tag input events injected by the server.
constexpr ULONG_PTR injection_tag = 0x44434147454e54ULL;
} // namespace dc

