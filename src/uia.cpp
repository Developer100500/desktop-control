#include "control.hpp"
#include <UIAutomation.h>

namespace dc
{
namespace
{
winrt::com_ptr<IUIAutomation> automation;
using Element = winrt::com_ptr<IUIAutomationElement>;
struct Reference
{
    HWND hwnd;
    std::string windowId;
    std::string observation;
    Element element;
    j::json locator;
};
std::map<std::string, Reference> registry;
std::deque<std::string> insertionOrder;

// Retain ref in this task's UIA worker and bound the number of live COM references.
std::string remember(Reference ref)
{
    auto id = uuid();
    if (registry.size() >= 8192)
    {
        registry.erase(insertionOrder.front());
        insertionOrder.pop_front();
    }
    registry.emplace(id, std::move(ref));
    insertionOrder.push_back(id);
    return id;
}

// Find one control under hwnd matching every exact property in locator.
Element locate(HWND hwnd, j::json const &locator)
{
    Element root;
    winrt::check_hresult(automation->ElementFromHandle(hwnd, root.put()));
    winrt::com_ptr<IUIAutomationCondition> filter;
    winrt::check_hresult(automation->get_ControlViewCondition(filter.put()));
    static const std::pair<const char *, PROPERTYID> fields[] = {
        {"name", UIA_NamePropertyId}, {"automation_id", UIA_AutomationIdPropertyId},
        {"control_type", UIA_ControlTypePropertyId}};
    for (auto const &[key, id] : fields)
    {
        if (!locator.contains(key))
            continue;
        VARIANT value{};
        if (id == UIA_ControlTypePropertyId)
        {
            value.vt = VT_I4;
            value.lVal = locator.at(key).get<LONG>();
        }
        else
        {
            auto text = wide(locator.at(key).get<std::string>());
            value.vt = VT_BSTR;
            value.bstrVal = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
            if (!value.bstrVal)
                throw std::bad_alloc();
        }
        winrt::com_ptr<IUIAutomationCondition> part, combined;
        auto hr = automation->CreatePropertyCondition(id, value, part.put());
        VariantClear(&value);
        winrt::check_hresult(hr);
        winrt::check_hresult(automation->CreateAndCondition(filter.get(), part.get(), combined.put()));
        filter = std::move(combined);
    }

    winrt::com_ptr<IUIAutomationElementArray> matches;
    winrt::check_hresult(root->FindAll(TreeScope_Descendants, filter.get(), matches.put()));
    int count{};
    if (matches)
        winrt::check_hresult(matches->get_Length(&count));
    if (!count)
        throw Error("ELEMENT_NOT_FOUND", "No control matches the locator");
    if (count != 1)
        throw Error("AMBIGUOUS_ELEMENT", "Multiple controls match; narrow the locator");

    Element result;
    winrt::check_hresult(matches->GetElement(0, result.put()));
    return result;
}

std::string bstr_text(BSTR text)
{
    std::string out = text ? utf8(std::wstring(text, SysStringLen(text))) : "";
    SysFreeString(text);
    return out;
}

j::json bounds(IUIAutomationElement *e)
{
    RECT r{};
    if (FAILED(e->get_CurrentBoundingRectangle(&r)))
        return nullptr;
    return rect_json(r);
}

// Read current properties of e for the public element identifier eid.
j::json describe(Element const &e, std::string const &eid)
{
    BSTR name{}, aid{};
    CONTROLTYPEID type{};
    BOOL enabled{}, focus{}, password{};
    e->get_CurrentName(&name);
    e->get_CurrentAutomationId(&aid);
    e->get_CurrentControlType(&type);
    e->get_CurrentIsEnabled(&enabled);
    e->get_CurrentHasKeyboardFocus(&focus);
    if (FAILED(e->get_CurrentIsPassword(&password)))
        password = TRUE;

    j::json node = {{"element_id", eid},
                 {"name", bstr_text(name)},
                 {"automation_id", bstr_text(aid)},
                 {"control_type", type},
                 {"bounds", bounds(e.get())},
                 {"enabled", bool(enabled)},
                 {"focused", bool(focus)},
                 {"password", bool(password)}};

    j::json patterns = j::json::array();
    for (auto p :
         std::vector<std::pair<PATTERNID, std::string>>{{UIA_InvokePatternId, "invoke"},
                                                        {UIA_ValuePatternId, "value"},
                                                        {UIA_TogglePatternId, "toggle"},
                                                        {UIA_SelectionItemPatternId, "selection"},
                                                        {UIA_ExpandCollapsePatternId, "expand_collapse"},
                                                        {UIA_ScrollPatternId, "scroll"},
                                                        {UIA_TextPatternId, "text"}})
    {
        winrt::com_ptr<IUnknown> object;
        if (SUCCEEDED(e->GetCurrentPattern(p.first, object.put())) && object)
            patterns.push_back(p.second);
    }
    node["patterns"] = patterns;

    if (!password)
    {
        winrt::com_ptr<IUIAutomationValuePattern> value;
        if (SUCCEEDED(e->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(value.put()))) &&
            value)
        {
            BSTR text{};
            if (SUCCEEDED(value->get_CurrentValue(&text)))
                node["value"] = bstr_text(text);
        }
        winrt::com_ptr<IUIAutomationTextPattern> text;
        if (SUCCEEDED(e->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(text.put()))) && text)
        {
            winrt::com_ptr<IUIAutomationTextRange> range;
            if (SUCCEEDED(text->get_DocumentRange(range.put())) && range)
            {
                BSTR content{};
                if (SUCCEEDED(range->GetText(16384, &content)))
                    node["text"] = bstr_text(content);
            }
        }
    }

    return node;
}

// Traverse hwnd for snapshot id within timeout ms. Empty windowId marks a transient wait probe.
j::json read_tree(HWND hwnd, std::string const &id, unsigned timeout, std::string const &windowId)
{
    // Read hwnd UIA tree for snapshot id; timeout bounds traversal in milliseconds.
    worker_event("reading_uia");

    winrt::com_ptr<IUIAutomationElement> root;
    winrt::check_hresult(automation->ElementFromHandle(hwnd, root.put()));
    winrt::com_ptr<IUIAutomationTreeWalker> walker;
    winrt::check_hresult(automation->get_ControlViewWalker(walker.put()));

    struct Item
    {
        winrt::com_ptr<IUIAutomationElement> e;
        int depth;
        std::string parent;
    };

    std::deque<Item> queue;
    queue.push_back({root, 0, ""});
    j::json nodes = j::json::array();
    auto started = Clock::now();
    bool truncated = false;
    while (!queue.empty())
    {
        if (nodes.size() >= 2000 || Clock::now() - started > std::chrono::milliseconds(timeout))
        {
            truncated = true;
            break;
        }

        auto item = queue.front();
        queue.pop_front();
        DWORD self = GetCurrentProcessId();
        int pid{};
        item.e->get_CurrentProcessId(&pid);
        if (DWORD(pid) == self)
            continue;

        auto eid = "element-" + std::to_string(nodes.size());
        if (!windowId.empty())
            eid = remember({hwnd, windowId, id, item.e, nullptr});
        auto node = describe(item.e, eid);
        node["parent_id"] = item.parent;
        node["depth"] = item.depth;
        nodes.push_back(node);

        if (item.depth >= 30)
        {
            winrt::com_ptr<IUIAutomationElement> child;
            if (SUCCEEDED(walker->GetFirstChildElement(item.e.get(), child.put())) && child)
                truncated = true;
            continue;
        }
        winrt::com_ptr<IUIAutomationElement> child;
        if (SUCCEEDED(walker->GetFirstChildElement(item.e.get(), child.put())))
        {
            while (child)
            {
                if (queue.size() + nodes.size() >= 2000 || Clock::now() - started > std::chrono::milliseconds(timeout))
                {
                    truncated = true;
                    break;
                }
                queue.push_back({child, item.depth + 1, eid});
                winrt::com_ptr<IUIAutomationElement> sibling;
                if (FAILED(walker->GetNextSiblingElement(child.get(), sibling.put())))
                    break;
                child = std::move(sibling);
            }
        }
    }
    return {{"observation_id", id}, {"elements", nodes}, {"truncated", truncated}};
}

template <class T> winrt::com_ptr<T> pattern(IUIAutomationElement *e, PATTERNID id)
{
    winrt::com_ptr<T> p;
    winrt::check_hresult(e->GetCurrentPatternAs(id, __uuidof(T), p.put_void()));
    if (!p)
        throw Error("PATTERN_UNSUPPORTED", "This element does not implement the requested pattern");
    return p;
}

// Verify that e still belongs to the requested top-level window hwnd.
void verify_owner(Element const &e, HWND hwnd)
{
    winrt::com_ptr<IUIAutomationElement> root;
    winrt::check_hresult(automation->ElementFromHandle(hwnd, root.put()));
    winrt::com_ptr<IUIAutomationTreeWalker> walker;
    winrt::check_hresult(automation->get_RawViewWalker(walker.put()));
    if (!walker || !root)
        throw Error("UIA_UNAVAILABLE", "UIA returned no root or tree walker");

    auto cursor = e;
    bool belongs = false;
    for (int i = 0; i < 128 && cursor; ++i)
    {
        BOOL same{};
        automation->CompareElements(cursor.get(), root.get(), &same);
        if (same)
        {
            belongs = true;
            break;
        }
        winrt::com_ptr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(cursor.get(), parent.put())))
            break;
        cursor = std::move(parent);
    }

    if (!belongs)
        throw Error("STALE_ELEMENT", "Element no longer belongs to target window");
}

// Resolve req by live object or locator scoped to hwnd and the server's window identity.
j::json interact(HWND hwnd, j::json const &req)
{
    auto window = req.at("window_id").get<std::string>();
    if (req.at("operation") == "find")
    {
        auto e = locate(hwnd, req);
        verify_owner(e, hwnd);
        auto id = remember({hwnd, window, "", {}, req});
        return describe(e, id);
    }

    auto id = req.at("element_id").get<std::string>();
    auto it = registry.find(id);
    if (it == registry.end() || it->second.hwnd != hwnd || it->second.windowId != window ||
        (req.contains("observation_id") && req.at("observation_id") != it->second.observation))
        throw Error("STALE_ELEMENT", "Find or observe the element again");

    auto const &ref = it->second;
    auto e = ref.element ? ref.element : locate(hwnd, ref.locator);
    verify_owner(e, hwnd);
    if (req.at("operation") == "get")
        return describe(e, id);

    BOOL enabled{};
    winrt::check_hresult(e->get_CurrentIsEnabled(&enabled));
    if (!enabled)
        throw Error("ELEMENT_DISABLED", "UIA element is disabled");

    auto action = req.at("action").get<std::string>();
    worker_event("element_action");
    // Once a provider operation is entered, an exception cannot prove no side effect occurred.
    try
    {
        if (action == "invoke")
            winrt::check_hresult(pattern<IUIAutomationInvokePattern>(e.get(), UIA_InvokePatternId)->Invoke());
        else if (action == "set_value")
        {
            BOOL password{};
            winrt::check_hresult(e->get_CurrentIsPassword(&password));
            if (password)
                throw Error("PASSWORD_ELEMENT", "Password controls are excluded");
            auto p = pattern<IUIAutomationValuePattern>(e.get(), UIA_ValuePatternId);
            BOOL ro{};
            winrt::check_hresult(p->get_CurrentIsReadOnly(&ro));
            if (ro)
                throw Error("READ_ONLY", "Element is read-only");
            auto text = wide(req.at("value").get<std::string>());
            BSTR value = SysAllocStringLen(text.data(), (UINT)text.size());
            if (!value)
                throw std::bad_alloc();
            HRESULT hr = p->SetValue(value);
            SysFreeString(value);
            winrt::check_hresult(hr);
        }
        else if (action == "toggle")
            winrt::check_hresult(pattern<IUIAutomationTogglePattern>(e.get(), UIA_TogglePatternId)->Toggle());
        else if (action == "select")
            winrt::check_hresult(
                pattern<IUIAutomationSelectionItemPattern>(e.get(), UIA_SelectionItemPatternId)->Select());
        else if (action == "expand")
            winrt::check_hresult(
                pattern<IUIAutomationExpandCollapsePattern>(e.get(), UIA_ExpandCollapsePatternId)->Expand());
        else if (action == "collapse")
            winrt::check_hresult(
                pattern<IUIAutomationExpandCollapsePattern>(e.get(), UIA_ExpandCollapsePatternId)
                    ->Collapse());
        else if (action == "scroll")
            winrt::check_hresult(pattern<IUIAutomationScrollPattern>(e.get(), UIA_ScrollPatternId)
                                     ->Scroll(static_cast<ScrollAmount>(req.value("horizontal", 2)),
                                              static_cast<ScrollAmount>(req.value("vertical", 2))));
        else
            throw Error("INVALID_ACTION", "Unsupported element action");
    }
    catch (winrt::hresult_error const &err)
    {
        throw Error("UIA_ACTION_FAILED", winrt::to_string(err.message()), "element_action", err.code().value,
                    true);
    }
    return {{"outcome", "delivered"}};
}
} // namespace

j::json uia_request(j::json const &req)
{
    // Dispatch UIA; req supplies target, operation and optional traversal timeout.
    if (!automation)
        winrt::check_hresult(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                              IID_PPV_ARGS(automation.put())));

    auto hwnd = reinterpret_cast<HWND>(req.at("hwnd").get<uint64_t>());
    if (!IsWindow(hwnd))
        throw Error("WINDOW_GONE", "UIA target no longer exists");

    if (req.at("operation") == "observe")
        return read_tree(hwnd, req.at("observation_id"), req.value("timeout_ms", unsigned(3000)),
                         req.value("window_id", ""));
    if (req.at("operation") == "action" || req.at("operation") == "find" || req.at("operation") == "get")
        return interact(hwnd, req);
    throw Error("INVALID_OPERATION", "Unknown UIA worker operation");
}
} // namespace dc
