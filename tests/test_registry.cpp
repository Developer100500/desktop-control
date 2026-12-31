#include "control.hpp"
#include <future>
#include <stdexcept>

namespace
{
// Fail with message when the test condition passed is false.
void expect(bool passed, char const *message)
{
    if (!passed)
        throw std::runtime_error(message);
}

// Host a private offscreen dialog on a pumping thread. ready receives its HWND and stop ends the loop.
void host_controls(std::stop_token stop, std::promise<HWND> ready)
{
    auto root = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"#32770", L"UIA test",
                                WS_POPUP | WS_VISIBLE, -30000, -30000, 300, 180,
                              nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

    if (!root)
    {
        ready.set_value(nullptr);
        return;
    }

    for (int id : {101, 102})
        CreateWindowW(L"BUTTON", L"Duplicate", WS_CHILD | WS_VISIBLE, 0, id - 80, 80, 20, root,
                      reinterpret_cast<HMENU>(INT_PTR(id)), nullptr, nullptr);
    auto edit = CreateWindowW(L"EDIT", L"before", WS_CHILD | WS_VISIBLE, 0, 60, 120, 25, root,
                              reinterpret_cast<HMENU>(103), nullptr, nullptr);

    std::stop_callback cleanup(stop, [root] {
        // Stop the message loop for the captured fixture root.
        PostMessageW(root, WM_APP + 2, 0, 0);
    });
    ready.set_value(root);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (msg.message == WM_APP + 1)
        {
            DestroyWindow(edit);
            edit = CreateWindowW(L"EDIT", L"replacement", WS_CHILD | WS_VISIBLE, 0, 60, 120, 25, root,
                                 reinterpret_cast<HMENU>(103), nullptr, nullptr);
        }
        else if (msg.message == WM_APP + 2)
            break;
        else
            DispatchMessageW(&msg);
    }

    DestroyWindow(root);
}

// Exercise the UIA registry via a separate worker in job, using state for deadlines.
void test_registry(dc::State &state, HANDLE job)
{
    using namespace dc;
    std::promise<HWND> ready;
    auto future = ready.get_future();
    std::jthread fixture(host_controls, std::move(ready));
    auto hwnd = future.get();
    expect(hwnd != nullptr, "Could not create offscreen UIA fixture");

    Worker worker(state, "uia", job);
    j::json req = {{"operation", "find"}, {"hwnd", reinterpret_cast<uint64_t>(hwnd)}, {"window_id", "test"},
                {"control_type", 50004}, {"automation_id", "103"}};
    auto edit = worker.call(req);
    expect(edit.value("value", "") == "before", "Find did not read the edit control");
    j::json get = {{"operation", "get"}, {"hwnd", req["hwnd"]}, {"window_id", "test"},
                {"element_id", edit["element_id"]}};

    auto rejected = [&](j::json request, std::string const &code) {
        // Check that request is rejected with the expected worker error code.
        try
        {
            worker.call(request);
        }
        catch (Error const &error)
        {
            if (error.code == code)
                return;
            throw;
        }
        throw std::runtime_error("Expected " + code);
    };

    req.erase("automation_id");
    req["control_type"] = 50000;
    req["name"] = "Duplicate";
    rejected(req, "AMBIGUOUS_ELEMENT");
    req["name"] = "Missing";
    rejected(req, "ELEMENT_NOT_FOUND");

    auto wrong = get;
    wrong["window_id"] = "other";
    rejected(wrong, "STALE_ELEMENT");

    j::json observe = {{"operation", "observe"}, {"hwnd", req["hwnd"]}, {"window_id", "test"},
                    {"observation_id", "first"}};
    auto tree = worker.call(observe);
    auto direct = get;
    direct["element_id"] = "";
    for (auto const &node : tree["elements"])
        if (node["control_type"] == 50004)
            direct["element_id"] = node["element_id"];
    observe["observation_id"] = "second";
    worker.call(observe);

    auto action = direct;
    action.update({{"operation", "action"}, {"action", "set_value"}, {"value", "after"}});
    action["observation_id"] = "wrong";
    rejected(action, "STALE_ELEMENT");
    action.erase("observation_id");
    worker.call(action, 5000, true);
    expect(worker.call(direct).at("value") == "after", "Lost live reference after action");
    expect(worker.call(get).at("value") == "after", "Locator missed new value");

    auto previous = GetDlgItem(hwnd, 103);
    PostMessageW(hwnd, WM_APP + 1, 0, 0);
    for (int i = 0; i < 100 && (!GetDlgItem(hwnd, 103) || GetDlgItem(hwnd, 103) == previous); ++i)
        Sleep(5);
    expect(worker.call(get).at("value") == "replacement", "Locator missed replacement");
    action["element_id"] = edit["element_id"];
    worker.call(action, 5000, true);
    expect(worker.call(get).at("value") == "after", "Locator action missed replacement");

    worker.reset();
    rejected(get, "STALE_ELEMENT");
}
}

int wmain(int argc, wchar_t **argv)
{
    // Run the fixture or dispatch a child UIA worker according to argc and argv.
    using namespace dc;
    try
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        if (argc >= 3 && std::wstring(argv[1]) == L"--worker")
            return worker_main(utf8(argv[2]));
        State state;
        Handle job(CreateJobObjectW(nullptr, nullptr));
        expect(bool(job), "Cannot create worker job");
        test_registry(state, job.value);
        return 0;
    }
    catch (std::exception const &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
