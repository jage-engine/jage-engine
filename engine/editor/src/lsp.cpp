#include "jage/editor/lsp.hpp"

#include <chrono>
#include <cstdio>

#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
std::string language_of(std::string_view file) { if (file.ends_with(".cs")) return "csharp"; if (file.ends_with(".cpp") || file.ends_with(".hpp") || file.ends_with(".h")) return "cpp"; return "plaintext"; }
}  // namespace

std::string file_uri(std::string_view path) { std::string out = "file://"; for (const char c : path) { if (c == ' ') out += "%20"; else out.push_back(c); } return out; }
std::string path_from_uri(std::string_view uri) { std::string p(uri.starts_with("file://") ? uri.substr(7) : uri); std::size_t at; while ((at = p.find("%20")) != std::string::npos) p.replace(at, 3, " "); return p; }

std::string LanguageServer::frame(std::string_view json) { return "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n" + std::string(json); }
bool LanguageServer::unframe(std::string& buffer, std::string& json) {
    const std::size_t header_end = buffer.find("\r\n\r\n");
    if (header_end == std::string::npos) return false;
    const std::size_t cl = buffer.find("Content-Length:");
    if (cl == std::string::npos || cl > header_end) { buffer.erase(0, header_end + 4); return false; }
    const std::size_t length = static_cast<std::size_t>(std::strtoul(buffer.c_str() + cl + 15, nullptr, 10));
    if (buffer.size() < header_end + 4 + length) return false;
    json = buffer.substr(header_end + 4, length);
    buffer.erase(0, header_end + 4 + length);
    return true;
}

LanguageServer::~LanguageServer() { stop(); }

bool LanguageServer::start(std::string_view program, std::span<const std::string_view> args, std::string_view root, std::string& error) {
    stop();
    process_ = std::make_unique<platform::Process>();
    root_ = std::string(root);
    if (!process_->start(platform::ProgramClass::UserSetting, program, args, root)) { error = "cannot start " + std::string(program); process_.reset(); return false; }
    Object caps;
    caps.emplace_back("textDocument", obj({{"publishDiagnostics", obj({{"relatedInformation", Value(false)}})}, {"hover", obj({{"contentFormat", [] { Array a; a.emplace_back("plaintext"); return Value(std::move(a)); }()}})}}));
    Object params;
    params.emplace_back("processId", Value(static_cast<std::int64_t>(platform::current_process_id())));
    params.emplace_back("rootUri", Value(file_uri(root)));
    params.emplace_back("capabilities", Value(std::move(caps)));
    Object msg;
    msg.emplace_back("jsonrpc", Value("2.0"));
    msg.emplace_back("id", Value(next_id_++));
    msg.emplace_back("method", Value("initialize"));
    msg.emplace_back("params", Value(std::move(params)));
    send(Value(std::move(msg)));
    // wait for the initialize response, then send initialized
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!initialized_ && std::chrono::steady_clock::now() < deadline) { (void)poll(); if (!process_->running()) break; }
    if (!initialized_) { error = std::string(program) + " did not answer initialize"; stop(); return false; }
    Object init;
    init.emplace_back("jsonrpc", Value("2.0"));
    init.emplace_back("method", Value("initialized"));
    init.emplace_back("params", Value(Object{}));
    send(Value(std::move(init)));
    return true;
}

void LanguageServer::stop() {
    if (process_ == nullptr) return;
    if (process_->running()) {
        Object msg;
        msg.emplace_back("jsonrpc", Value("2.0"));
        msg.emplace_back("id", Value(next_id_++));
        msg.emplace_back("method", Value("shutdown"));
        send(Value(std::move(msg)));
        Object exit;
        exit.emplace_back("jsonrpc", Value("2.0"));
        exit.emplace_back("method", Value("exit"));
        send(Value(std::move(exit)));
        process_->close_stdin();
        if (process_->wait(2000) < 0) process_->kill();
    }
    process_.reset();
    initialized_ = false;
}

void LanguageServer::send(const Value& message) { if (process_ != nullptr) (void)process_->write(frame(core::json::write(message))); }

void LanguageServer::open_document(std::string_view file) {
    if (process_ == nullptr) return;
    std::string text;
    (void)platform::read_text(file, text);
    versions_[std::string(file)] = 1;
    Object doc;
    doc.emplace_back("uri", Value(file_uri(file)));
    doc.emplace_back("languageId", Value(language_of(file)));
    doc.emplace_back("version", Value(1));
    doc.emplace_back("text", Value(text));
    Object msg;
    msg.emplace_back("jsonrpc", Value("2.0"));
    msg.emplace_back("method", Value("textDocument/didOpen"));
    msg.emplace_back("params", obj({{"textDocument", Value(std::move(doc))}}));
    send(Value(std::move(msg)));
}

void LanguageServer::change_document(std::string_view file, std::string_view text) {
    if (process_ == nullptr) return;
    const int version = ++versions_[std::string(file)];
    Array changes;
    changes.emplace_back(obj({{"text", Value(std::string(text))}}));
    Object msg;
    msg.emplace_back("jsonrpc", Value("2.0"));
    msg.emplace_back("method", Value("textDocument/didChange"));
    msg.emplace_back("params", obj({{"textDocument", obj({{"uri", Value(file_uri(file))}, {"version", Value(static_cast<std::int64_t>(version))}})}, {"contentChanges", Value(std::move(changes))}}));
    send(Value(std::move(msg)));
}

bool LanguageServer::handle(const Value& message) {
    const Value* method = message.find("method");
    if (method != nullptr && method->as_string() == "textDocument/publishDiagnostics") {
        const Value* params = message.find("params");
        if (params == nullptr) return false;
        const std::string file = path_from_uri(params->find("uri") != nullptr ? params->find("uri")->as_string() : "");
        std::vector<LspDiagnostic> list;
        if (const Value* diags = params->find("diagnostics")) for (const Value& d : diags->as_array()) {
            LspDiagnostic out;
            out.file = file;
            if (const Value* range = d.find("range")) if (const Value* start = range->find("start")) { if (const Value* l = start->find("line")) out.line = static_cast<int>(l->as_int()) + 1; if (const Value* c = start->find("character")) out.column = static_cast<int>(c->as_int()) + 1; }
            if (const Value* sev = d.find("severity")) out.severity = static_cast<int>(sev->as_int());
            if (const Value* m = d.find("message")) out.message = m->as_string();
            list.push_back(std::move(out));
        }
        diagnostics_[file] = std::move(list);
        return true;
    }
    if (const Value* id = message.find("id")) {
        if (method != nullptr) {
            // a server request: answer the ones that need an answer with an empty result
            Object reply;
            reply.emplace_back("jsonrpc", Value("2.0"));
            reply.emplace_back("id", *id);
            reply.emplace_back("result", Value());
            send(Value(std::move(reply)));
            return false;
        }
        if (id->type() == core::json::Type::Int) { responses_[id->as_int()] = message; if (id->as_int() == 1) initialized_ = message.find("result") != nullptr; }
    }
    return false;
}

bool LanguageServer::poll() {
    if (process_ == nullptr) return false;
    bool changed = false;
    (void)process_->read(buffer_, 0);
    std::string json;
    while (unframe(buffer_, json)) {
        Value v;
        core::json::ParseError perr;
        if (core::json::parse(json, v, perr) && handle(v)) changed = true;
    }
    return changed;
}

std::vector<LspDiagnostic> LanguageServer::diagnostics(std::string_view file) const { const auto it = diagnostics_.find(std::string(file)); return it == diagnostics_.end() ? std::vector<LspDiagnostic>{} : it->second; }

bool LanguageServer::hover(std::string_view file, int line, int column, std::string& out, int timeout_ms) {
    if (process_ == nullptr || !initialized_) return false;
    const std::int64_t id = next_id_++;
    Object msg;
    msg.emplace_back("jsonrpc", Value("2.0"));
    msg.emplace_back("id", Value(id));
    msg.emplace_back("method", Value("textDocument/hover"));
    msg.emplace_back("params", obj({{"textDocument", obj({{"uri", Value(file_uri(file))}})}, {"position", obj({{"line", Value(static_cast<std::int64_t>(line - 1))}, {"character", Value(static_cast<std::int64_t>(column - 1))}})}}));
    send(Value(std::move(msg)));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        (void)poll();
        const auto it = responses_.find(id);
        if (it != responses_.end()) {
            const Value* result = it->second.find("result");
            out.clear();
            if (result != nullptr && result->type() == core::json::Type::Object) { if (const Value* c = result->find("contents")) { if (c->type() == core::json::Type::String) out = c->as_string(); else if (const Value* v = c->find("value")) out = v->as_string(); } }
            responses_.erase(it);
            return true;
        }
        if (!process_->read(buffer_, 20)) return false;
    }
    return false;
}

}  // namespace jage::editor
