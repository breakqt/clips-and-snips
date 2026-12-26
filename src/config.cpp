#include "config.h"
#include "hotkey.h"
#include "text.h"
#include <algorithm>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

using namespace winrt::Windows::Data::Json;

static IJsonValue find(const JsonObject& o, const wchar_t* key, JsonValueType type, const char* expected) {
    if (!o.HasKey(key)) return nullptr;
    const IJsonValue v = o.GetNamedValue(key);
    if (v.ValueType() != type) throw std::runtime_error(utf8(key) + " must be " + expected);
    return v;
}

static void read(const JsonObject& o, const wchar_t* key, std::wstring& out) {
    if (const auto v = find(o, key, JsonValueType::String, "text in quotes")) out = v.GetString();
}

static void read(const JsonObject& o, const wchar_t* key, bool& out) {
    if (const auto v = find(o, key, JsonValueType::Boolean, "true or false")) out = v.GetBoolean();
}

static void read(const JsonObject& o, const wchar_t* key, double& out, double min, double max) {
    const auto v = find(o, key, JsonValueType::Number, "a number");
    if (!v) return;
    out = v.GetNumber();
    if (!(out >= min && out <= max)) {
        char buf[96];
        snprintf(buf, sizeof buf, " must be between %g and %g", min, max);
        throw std::runtime_error(utf8(key) + buf);
    }
}

static void read(const JsonObject& o, const wchar_t* key, int& out, int min, int max) {
    double d = out;
    read(o, key, d, min, max);
    out = int(d);
}

static void oneOf(const wchar_t* key, const std::wstring& v, std::initializer_list<const wchar_t*> allowed) {
    std::string list;
    for (const auto* a : allowed) {
        if (v == a) return;
        list += (list.empty() ? "" : ", ") + utf8(a);
    }
    throw std::runtime_error(utf8(key) + " must be one of: " + list);
}

Config Config::parse(const std::string& json) {
    JsonObject o{nullptr};
    if (!JsonObject::TryParse(winrt::to_hstring(json), o))
        throw std::runtime_error("not valid JSON (check commas and quotes; write \\\\ or / in folder names)");
    Config c;
    read(o, L"hotkey", c.hotkey);
    read(o, L"bufferSeconds", c.bufferSeconds, 5, 600);
    read(o, L"fps", c.fps, 1, 240);
    read(o, L"bitrateMbps", c.bitrateMbps, 0, 500);
    read(o, L"encoder", c.encoder);
    read(o, L"recordCodec", c.recordCodec);
    read(o, L"capture", c.capture);
    read(o, L"audio", c.audio);
    read(o, L"microphone", c.microphone);
    read(o, L"clipFolder", c.clipFolder);
    read(o, L"storageLimitGB", c.storageLimitGB, 0, 1e6);
    read(o, L"exportLimitMB", c.exportLimitMB, 1, 4000);
    read(o, L"exportCodec", c.exportCodec);
    read(o, L"saveSound", c.saveSound);
    Hotkey::parse(c.hotkey);
    oneOf(L"capture", c.capture, {L"auto", L"wgc", L"dda"});
    oneOf(L"audio", c.audio, {L"system", L"game", L"none"});
    oneOf(L"recordCodec", c.recordCodec, {L"h264", L"av1"});
    oneOf(L"exportCodec", c.exportCodec, {L"h264", L"av1"});
    if (c.microphone.empty()) throw std::runtime_error("microphone needs a name, default or none");
    if (const auto apps = find(o, L"apps", JsonValueType::Array, "a list in [ ]")) {
        for (const auto& item : apps.GetArray()) {
            if (item.ValueType() != JsonValueType::Object) throw std::runtime_error("apps: each entry goes in { }");
            AppRule r;
            const JsonObject a = item.GetObject();
            read(a, L"exe", r.exe);
            read(a, L"name", r.name);
            read(a, L"ignore", r.ignore);
            std::replace(r.exe.begin(), r.exe.end(), L'/', L'\\');
            if (r.exe.empty() || (r.name.empty() && !r.ignore))
                throw std::runtime_error("apps: each entry needs exe, plus name or \"ignore\": true");
            c.apps.push_back(std::move(r));
        }
    }
    return c;
}

std::string Config::json() const {
    const auto num = [](double d) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.10g", d);
        return std::string(buf);
    };
    std::string s = "{\n";
    s += "  \"hotkey\": " + jsonText(hotkey) + ",\n";
    s += "  \"bufferSeconds\": " + num(bufferSeconds) + ",\n";
    s += "  \"fps\": " + num(fps) + ",\n";
    s += "  \"bitrateMbps\": " + num(bitrateMbps) + ",\n";
    s += "  \"encoder\": " + jsonText(encoder) + ",\n";
    s += "  \"recordCodec\": " + jsonText(recordCodec) + ",\n";
    s += "  \"capture\": " + jsonText(capture) + ",\n";
    s += "  \"audio\": " + jsonText(audio) + ",\n";
    s += "  \"microphone\": " + jsonText(microphone) + ",\n";
    s += "  \"clipFolder\": " + jsonText(clipFolder) + ",\n";
    s += "  \"storageLimitGB\": " + num(storageLimitGB) + ",\n";
    s += "  \"exportLimitMB\": " + num(exportLimitMB) + ",\n";
    s += "  \"exportCodec\": " + jsonText(exportCodec) + ",\n";
    s += std::string("  \"saveSound\": ") + (saveSound ? "true" : "false") + ",\n";
    s += "  \"apps\": [";
    for (size_t i = 0; i < apps.size(); ++i) {
        s += (i ? ",\n    { " : "\n    { ") + ("\"exe\": " + jsonText(apps[i].exe));
        s += apps[i].ignore ? ", \"ignore\": true }" : ", \"name\": " + jsonText(apps[i].name) + " }";
    }
    return s + (apps.empty() ? "]\n}\n" : "\n  ]\n}\n");
}

const AppRule* Config::rule(const std::wstring& exePath) const {
    const std::wstring path = lower(exePath), file = path.substr(path.find_last_of(L'\\') + 1);
    const AppRule* byName = nullptr;
    for (const auto& r : apps) {
        const std::wstring e = lower(r.exe);
        if (e == path) return &r;
        if (e == file) byName = &r;
    }
    return byName;
}

void Config::setRule(AppRule r) {
    // A full path outranks a bare name, so a hand-typed one can stay.
    removeRule(r.exe);
    apps.push_back(std::move(r));
}

void Config::removeRule(const std::wstring& exe) {
    std::erase_if(apps, [&](const AppRule& r) { return lower(r.exe) == lower(exe); });
}

bool Config::recordsLike(const Config& o) const {
    return bufferSeconds == o.bufferSeconds && fps == o.fps && bitrateMbps == o.bitrateMbps && encoder == o.encoder &&
           recordCodec == o.recordCodec && capture == o.capture && audio == o.audio && microphone == o.microphone;
}
