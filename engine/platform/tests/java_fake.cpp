// The fake Java world of the platform::java tests (manual 04, "Java calls").
#include "java_fake.hpp"
#include "jage/platform/time.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <thread>

namespace jage::platform::java::fake {

std::function<void()> g_slow_hook;
constinit thread_local int g_inside = 0;  // the counting operator new of a test leaves the fake's own allocations out

namespace {

struct Inside {
    Inside() { ++g_inside; }
    ~Inside() { --g_inside; }
};

struct PendingException {
    bool pending = false;
    std::string cls, message;
};
constinit thread_local std::optional<PendingException> t_pending_slot;
PendingException& pending() noexcept { return t_pending_slot ? *t_pending_slot : t_pending_slot.emplace(); }

std::size_t size_of(Type t) {
    switch (t) {
        case Type::Boolean: case Type::Byte: return 1;
        case Type::Char: case Type::Short: return 2;
        case Type::Int: case Type::Float: return 4;
        default: return 8;
    }
}

Type type_of(char c) {
    switch (c) {
        case 'Z': return Type::Boolean;
        case 'B': return Type::Byte;
        case 'C': return Type::Char;
        case 'S': return Type::Short;
        case 'I': return Type::Int;
        case 'J': return Type::Long;
        case 'F': return Type::Float;
        case 'D': return Type::Double;
        default: return Type::Object;
    }
}

std::mutex& marks_mutex() {
    static std::mutex* m = new std::mutex;  // never destroyed: a thread's mark can end after the statics
    return *m;
}

}  // namespace

// A thread's attachment to a Fake: the Fake disowns its marks when it ends, so a mark never writes into a dead Fake at thread exit.
struct ThreadMark {
    Fake* owner = nullptr;
    bool java = false;
    ~ThreadMark() {
        std::lock_guard lock(marks_mutex());
        if (owner == nullptr) return;
        owner->detaches.fetch_add(1);
        owner->attached_.fetch_sub(1);
        std::erase(owner->marks_, this);
    }
};

namespace {
constinit thread_local ThreadMark t_mark;
}  // namespace

const Fake* thread_mark_owner() noexcept { return t_mark.owner; }

Fake::Fake() {
    define("java.lang.Object", "");
    define("java.lang.Class");
    define("java.lang.CharSequence");
    define("java.io.Serializable");
    define("java.lang.String", "java.lang.Object", {"java.lang.CharSequence", "java.io.Serializable"});
    for (const char* name : {"java.lang.Boolean", "java.lang.Byte", "java.lang.Character", "java.lang.Short", "java.lang.Integer", "java.lang.Long", "java.lang.Float", "java.lang.Double"})
        define(name, "java.lang.Object", {"java.io.Serializable"});
}

Fake::~Fake() {
    pump_ui();
    for (std::thread& t : ui_threads) t.join();
    std::lock_guard lock(marks_mutex());
    for (ThreadMark* m : marks_) m->owner = nullptr;
}

void Fake::pump_ui() {
    {
        std::lock_guard lock(ui_mutex);
        ui_pumped = true;
    }
    ui_pumped_cv.notify_all();
}

Class& Fake::define(std::string name, std::string_view super, std::vector<std::string_view> interfaces) {
    Inside in;
    auto c = std::make_unique<Class>();
    c->name = std::move(name);
    if (!super.empty()) c->super = find(super);
    for (std::string_view i : interfaces) c->interfaces.push_back(find(i));
    Class& out = *c;
    classes_.push_back(std::move(c));
    return out;
}

Class* Fake::find(std::string_view name) {
    for (auto& c : classes_)
        if (c->name == name) return c.get();
    return nullptr;
}

Class* Fake::array_of(Class* component, Type element) {
    std::string name = "[";
    if (component != nullptr) name += component->array ? component->name : "L" + component->name + ";";
    else {
        const char* letters = "?ZBCSIJFD";
        name += letters[static_cast<int>(element)];
    }
    if (Class* c = find(name)) return c;
    Class& c = define(name, "java.lang.Object", {"java.io.Serializable"});
    c.array = true;
    c.component = component;
    c.element = component != nullptr ? Type::Object : element;
    return &c;
}

Method& Fake::method(Class& c, std::string name, std::string descriptor, bool is_static, Body body) {
    Inside in;
    auto m = std::make_unique<Method>();
    m->owner = &c;
    m->name = std::move(name);
    m->descriptor = std::move(descriptor);
    m->is_static = is_static;
    m->body = std::move(body);
    Method& out = *m;
    c.methods.push_back(std::move(m));
    return out;
}

Field& Fake::field(Class& c, std::string name, std::string descriptor, bool is_static) {
    Inside in;
    auto f = std::make_unique<Field>();
    f->owner = &c;
    f->name = std::move(name);
    f->descriptor = std::move(descriptor);
    f->is_static = is_static;
    f->value.j = 0;
    Field& out = *f;
    c.fields.push_back(std::move(f));
    return out;
}

Object* Fake::make(Class& c) {
    Inside in;
    std::lock_guard lock(mutex_);
    auto o = std::make_unique<Object>();
    o->cls = &c;
    Object* out = o.get();
    objects_.push_back(std::move(o));
    return out;
}

Object* Fake::make_string(std::u16string_view text) {
    Object* o = make(*find("java.lang.String"));
    Inside in;
    o->text = std::u16string(text);
    return o;
}

void Fake::raise(std::string exception_class, std::string message) {
    Inside in;
    PendingException& p = pending();
    p.pending = true;
    p.cls = std::move(exception_class);
    p.message = std::move(message);
}

// JNI forbids nearly every call while an exception is pending (developer.android.com/training/articles/perf-jni); each one is counted.
void Fake::guard() {
    if (pending().pending) violations.fetch_add(1);
}

Ref Fake::box(Object* o, bool global) {
    if (o == nullptr) return nullptr;
    Inside in;
    std::lock_guard lock(mutex_);
    auto b = std::make_unique<Box>(Box{o, global});
    Ref r = b.get();
    boxes_.push_back(std::move(b));
    (global ? globals : locals).fetch_add(1);
    return r;
}

Ref Fake::local(Object* o) { return box(o, false); }
Object* Fake::deref(Ref r) { return r == nullptr ? nullptr : static_cast<Box*>(r)->object; }

void Fake::mark_java_thread() { t_mark.java = true; }

bool Fake::is_assignable(const Class* from, const Class* to) const {
    if (from == nullptr || to == nullptr) return false;
    if (from == to || to->name == "java.lang.Object") return true;
    if (from->array && to->array) {
        if (from->component == nullptr || to->component == nullptr) return from->element == to->element && from->component == to->component;
        return is_assignable(from->component, to->component);
    }
    if (from->array) return to->name == "java.io.Serializable";
    for (const Class* i : from->interfaces)
        if (is_assignable(i, to)) return true;
    return is_assignable(from->super, to);
}

bool Fake::available() noexcept { return have_activity; }

bool Fake::attach() noexcept {
    if (t_mark.java) return true;
    std::lock_guard lock(marks_mutex());
    if (t_mark.owner == this) return true;
    Inside in;
    if (t_mark.owner != nullptr) std::erase(t_mark.owner->marks_, &t_mark);
    t_mark.owner = this;
    marks_.push_back(&t_mark);
    attaches.fetch_add(1);
    attached_.fetch_add(1);
    return true;
}

std::uint32_t Fake::attached_threads() noexcept { return attached_.load(); }

Ref Fake::activity() noexcept {
    guard();
    return have_activity ? box(activity_object, false) : nullptr;
}

Ref Fake::load_class(std::string_view binary) noexcept {
    guard();
    Inside in;
    Class* c = find(binary);
    if (c == nullptr && binary.size() > 1 && binary.front() == '[') {
        const std::string_view e = binary.substr(1);
        if (e.size() == 1) c = array_of(nullptr, type_of(e[0]));
        else if (e.front() == 'L' && e.back() == ';')
            if (Class* comp = find(e.substr(1, e.size() - 2))) c = array_of(comp, Type::Object);
    }
    if (c == nullptr) {
        raise("java.lang.ClassNotFoundException", std::string(binary));
        return nullptr;
    }
    return box(class_object(*c), false);
}

Object* Fake::class_object(Class& c) {
    if (c.object == nullptr) c.object = make(*find("java.lang.Class"));
    return c.object;
}

Ref Fake::object_class(Ref object) noexcept {
    guard();
    Object* o = deref(object);
    return o == nullptr ? nullptr : box(class_object(*o->cls), false);
}

namespace {
Class* from_class_ref(const std::vector<std::unique_ptr<Class>>& classes, Ref r) {
    Object* o = Fake::deref(r);
    for (const auto& c : classes)
        if (c->object == o) return c.get();
    return nullptr;
}
}  // namespace

bool Fake::class_name(Ref cls, std::string& out) noexcept {
    guard();
    Inside in;
    Class* c = from_class_ref(classes_, cls);
    if (c == nullptr) return false;
    out = c->name;
    return true;
}

Id Fake::lookup(Ref cls, MemberKind kind, const char* name, const char* descriptor) noexcept {
    guard();
    Inside in;
    lookups.fetch_add(1);
    Class* c = from_class_ref(classes_, cls);
    const bool field = kind == MemberKind::Field || kind == MemberKind::StaticField;
    const bool want_static = kind == MemberKind::StaticMethod || kind == MemberKind::StaticField;
    for (Class* k = c; k != nullptr; k = kind == MemberKind::Constructor ? nullptr : k->super) {
        if (field) {
            for (auto& f : k->fields)
                if (f->name == name && f->descriptor == descriptor && f->is_static == want_static) return f.get();
        } else {
            for (auto& m : k->methods)
                if (m->name == name && m->descriptor == descriptor && m->is_static == want_static) return m.get();
        }
    }
    raise(field ? "java.lang.NoSuchFieldError" : "java.lang.NoSuchMethodError", name);
    return nullptr;
}

bool Fake::members(Ref cls, MemberKind kind, std::string_view name, std::vector<detail::Listed>& out) noexcept {
    guard();
    Inside in;
    listings.fetch_add(1);
    Class* c = from_class_ref(classes_, cls);
    const bool field = kind == MemberKind::Field || kind == MemberKind::StaticField;
    std::vector<std::string> seen;
    for (Class* k = c; k != nullptr; k = kind == MemberKind::Constructor ? nullptr : k->super) {
        if (field) {
            for (auto& f : k->fields)
                if (f->name == name) {
                    out.push_back({f->descriptor, f->is_static, f.get()});
                    return true;
                }
            continue;
        }
        for (auto& m : k->methods) {
            const bool ctor = m->name == "<init>";
            if (ctor != (kind == MemberKind::Constructor) || (!ctor && m->name != name)) continue;
            bool hidden = false;
            for (const std::string& s : seen) hidden |= s == m->descriptor;
            if (hidden) continue;
            seen.push_back(m->descriptor);
            out.push_back({m->descriptor, m->is_static, m.get()});
        }
    }
    return true;
}

bool Fake::instance_of(Ref object, Ref cls) noexcept {
    guard();
    instance_checks.fetch_add(1);
    Object* o = deref(object);
    return o == nullptr || is_assignable(o->cls, from_class_ref(classes_, cls));
}

bool Fake::assignable(Ref from, Ref to) noexcept {
    guard();
    return is_assignable(from_class_ref(classes_, from), from_class_ref(classes_, to));
}
bool Fake::same(Ref a, Ref b) noexcept {
    guard();
    return deref(a) == deref(b);
}

Slot Fake::invoke(Id id, MemberKind kind, Ref target, Type, const Slot* args) noexcept {
    guard();
    auto* m = static_cast<Method*>(id);
    if (Object* proxied = kind == MemberKind::Method ? deref(target) : nullptr; proxied != nullptr && proxied->proxy_callback != 0 && m->owner->name != "java.lang.Object")
        return proxy_invoke(*m, proxied, args);
    if (kind == MemberKind::Constructor) {
        Class* c = from_class_ref(classes_, target);
        Object* o = make(*c);
        if (m->body) (void)m->body(*this, o, args);
        Slot s;
        s.l = pending().pending ? nullptr : box(o, false);
        return s;
    }
    Object* self = kind == MemberKind::StaticMethod ? nullptr : deref(target);
    if (self != nullptr && !is_assignable(self->cls, m->owner)) {
        violations.fetch_add(1);  // CheckJNI: wrong type for 'this'
        return Slot{};
    }
    return m->body(*this, self, args);
}

double Fake::reference_ns(Ref receiver, std::uint32_t calls) noexcept {
    guard();
    Class* c = find(receiver == nullptr ? "java.lang.Math" : "java.lang.Object");
    Method* m = nullptr;
    for (auto& candidate : c->methods)
        if (candidate->descriptor == (receiver == nullptr ? "(I)I" : "()I")) m = candidate.get();
    if (m == nullptr || calls == 0) return -1;
    const MemberKind kind = receiver == nullptr ? MemberKind::StaticMethod : MemberKind::Method;
    Slot arg{};
    std::int64_t sum = 0;
    const std::int64_t start = monotonic_ns();
    for (std::uint32_t i = 0; i < calls; ++i) {
        arg.i = -static_cast<std::int32_t>(i & 0xFFFF);
        sum += invoke(m, kind, receiver, Type::Int, &arg).i & 1;
    }
    return sum < 0 ? -1 : static_cast<double>(monotonic_ns() - start) / calls;
}

Slot Fake::get_field(Id id, bool is_static, Ref target, Type) noexcept {
    guard();
    auto* f = static_cast<Field*>(id);
    if (is_static) {
        Slot s = f->value;
        if (f->descriptor[0] == 'L' || f->descriptor[0] == '[') s.l = box(static_cast<Object*>(f->value.l), false);
        return s;
    }
    Object* o = deref(target);
    if (!is_assignable(o->cls, f->owner)) {
        violations.fetch_add(1);  // CheckJNI: a jfieldID of one class with an instance of another
        return Slot{};
    }
    Inside in;
    Slot s = o->fields[f->name];
    if (f->descriptor[0] == 'L' || f->descriptor[0] == '[') s.l = box(static_cast<Object*>(s.l), false);
    return s;
}

void Fake::set_field(Id id, bool is_static, Ref target, Type, Slot value) noexcept {
    guard();
    auto* f = static_cast<Field*>(id);
    if (f->descriptor[0] == 'L' || f->descriptor[0] == '[') value.l = deref(value.l);
    if (is_static) f->value = value;
    else if (!is_assignable(deref(target)->cls, f->owner)) violations.fetch_add(1);
    else {
        Inside in;
        deref(target)->fields[f->name] = value;
    }
}

Ref Fake::new_string(const char16_t* text, std::int32_t length) noexcept {
    guard();
    if (fail_next_string.exchange(false)) {
        raise("java.lang.OutOfMemoryError", "a test's string");
        return nullptr;
    }
    return box(make_string({text, static_cast<std::size_t>(length)}), false);
}
std::int32_t Fake::string_length(Ref s) noexcept {
    guard();
    return static_cast<std::int32_t>(deref(s)->text.size());
}
void Fake::string_region(Ref s, std::int32_t length, char16_t* out) noexcept {
    guard();
    std::memcpy(out, deref(s)->text.data(), static_cast<std::size_t>(length) * 2);
}

Ref Fake::new_array(Type element, std::int32_t length, Ref element_class) noexcept {
    guard();
    Inside in;
    Class* cls = element == Type::Object ? array_of(from_class_ref(classes_, element_class), Type::Object) : array_of(nullptr, element);
    Object* o = make(*cls);
    if (element == Type::Object) o->refs.assign(static_cast<std::size_t>(length), nullptr);
    else o->elements.assign(static_cast<std::size_t>(length) * size_of(element), 0);
    return box(o, false);
}

std::int32_t Fake::array_length(Ref array) noexcept {
    guard();
    Object* o = deref(array);
    return static_cast<std::int32_t>(o->cls->component != nullptr ? o->refs.size() : o->elements.size() / size_of(o->cls->element));
}

void Fake::set_region(Ref array, Type element, std::int32_t length, const void* data) noexcept {
    guard();
    std::memcpy(deref(array)->elements.data(), data, static_cast<std::size_t>(length) * size_of(element));
}
void Fake::get_region(Ref array, Type element, std::int32_t length, void* out) noexcept {
    guard();
    std::memcpy(out, deref(array)->elements.data(), static_cast<std::size_t>(length) * size_of(element));
}

Ref Fake::array_element(Ref array, std::int32_t index) noexcept {
    guard();
    return box(deref(array)->refs[static_cast<std::size_t>(index)], false);
}

void Fake::set_array_element(Ref array, std::int32_t index, Ref value) noexcept {
    guard();
    Object* a = deref(array);
    Object* v = deref(value);
    if (v != nullptr && !is_assignable(v->cls, a->cls->component)) {
        raise("java.lang.ArrayStoreException", v->cls->name);
        return;
    }
    a->refs[static_cast<std::size_t>(index)] = v;
}

bool Fake::take_exception(std::string& exception_class, std::string& message) noexcept {
    PendingException& p = pending();
    if (!p.pending) return false;
    p.pending = false;
    exception_class = p.cls;
    message = p.message;
    return true;
}

Ref Fake::new_global(Ref r) noexcept {
    guard();
    return box(deref(r), true);
}

void Fake::delete_global(Ref r) noexcept {
    if (r == nullptr) return;
    auto* b = static_cast<Box*>(r);
    if (b->global) globals.fetch_sub(1);
    b->object = nullptr;
}

void Fake::delete_local(Ref r) noexcept {
    if (r == nullptr) return;
    auto* b = static_cast<Box*>(r);
    if (!b->global) locals.fetch_sub(1);
    b->object = nullptr;
}

Ref Fake::new_local(Ref r) noexcept {
    guard();
    return box(deref(r), false);
}

bool Fake::callbacks_registered() noexcept { return callbacks; }

Ref Fake::proxy(std::uint64_t callback, const Ref* interfaces, std::uint32_t count) noexcept {
    guard();
    std::vector<Class*> implemented;
    {
        Inside in;
        for (std::uint32_t i = 0; i < count; ++i) implemented.push_back(from_class_ref(classes_, interfaces[i]));
    }
    if (std::find(implemented.begin(), implemented.end(), nullptr) != implemented.end()) {
        raise("java.lang.IllegalArgumentException", "not an interface");
        return nullptr;
    }
    Inside in;
    Class& c = define("$Proxy" + std::to_string(proxies.fetch_add(1)));
    c.interfaces = std::move(implemented);
    Object* o = make(c);
    o->proxy_callback = callback;
    return box(o, false);
}

Type Fake::unbox(Ref object, Slot& value) noexcept {
    guard();
    Object* o = deref(object);
    if (o == nullptr || o->boxed == Type::Void) return Type::Void;
    Inside in;
    value = o->fields["value"];
    return o->boxed;
}

Ref Fake::box(Type type, Slot value) noexcept {
    guard();
    return box(make_box(type, value), false);
}

Object* Fake::make_box(Type type, Slot value) {
    static constexpr const char* kNames[] = {nullptr, "java.lang.Boolean", "java.lang.Byte", "java.lang.Character", "java.lang.Short",
                                             "java.lang.Integer", "java.lang.Long", "java.lang.Float", "java.lang.Double"};
    const auto t = static_cast<std::size_t>(type);
    if (t == 0 || t > 8) return nullptr;
    Object* o = make(*find(kNames[t]));
    Inside in;
    o->boxed = type;
    o->fields["value"] = value;
    return o;
}

namespace {
const Method* find_method(const Class* c, std::string_view name, std::string_view descriptor) {
    if (c == nullptr) return nullptr;
    for (const auto& m : c->methods)
        if (m->name == name && m->descriptor == descriptor) return m.get();
    for (const Class* i : c->interfaces)
        if (const Method* m = find_method(i, name, descriptor)) return m;
    return find_method(c->super, name, descriptor);
}
}  // namespace

Slot Fake::call_method(Object* target, std::string_view name, std::string_view descriptor, const Slot* args) {
    const Method* m = nullptr;
    {
        Inside in;
        m = find_method(target->cls, name, descriptor);
    }
    if (m == nullptr) return Slot{};
    if (target->proxy_callback != 0) return proxy_invoke(*m, target, args);
    return m->body ? m->body(*this, target, args) : Slot{};
}

// What Proxy and JageCallback.invoke do: the arguments boxed into an Object[], the native call, the answer coerced to the return type.
Slot Fake::proxy_invoke(const Method& m, Object* self, const Slot* args) {
    std::vector<Object*> boxed;
    char ret = 'V';
    {
        Inside in;
        const std::string& d = m.descriptor;
        std::size_t at = 1;
        for (std::size_t i = 0; at < d.size() && d[at] != ')'; ++i) {
            const std::size_t start = at;
            while (d[at] == '[') ++at;
            if (d[at] == 'L') at = d.find(';', at);
            ++at;
            boxed.push_back(start + 1 == at && d[start] != 'L' ? make_box(type_of(d[start]), args[i]) : deref(args[i].l));
        }
        ret = d[at + 1];
    }
    Ref name = box(make_string(std::u16string(m.name.begin(), m.name.end())), false);
    Ref array = nullptr;
    {
        Inside in;
        Object* a = make(*array_of(find("java.lang.Object"), Type::Object));
        a->refs = boxed;
        array = box(a, false);
    }
    Ref answer = callbacks ? detail::dispatch_callback(self->proxy_callback, name, array) : nullptr;
    delete_local(name);
    delete_local(array);
    if (ret == 'L' || ret == '[') {
        Slot s;
        s.l = answer;
        return s;
    }
    Slot s{};
    s.j = 0;
    Object* o = deref(answer);
    if (o != nullptr && o->boxed != Type::Void) {
        Inside in;
        const Slot v = o->fields["value"];
        std::int64_t whole = 0;
        double real = 0;
        switch (o->boxed) {
            case Type::Boolean: whole = v.z; break;
            case Type::Byte: whole = v.b; break;
            case Type::Char: whole = v.c; break;
            case Type::Short: whole = v.s; break;
            case Type::Int: whole = v.i; break;
            case Type::Long: whole = v.j; break;
            case Type::Float: real = static_cast<double>(v.f); whole = static_cast<std::int64_t>(v.f); break;
            default: real = v.d; whole = static_cast<std::int64_t>(v.d); break;
        }
        if (o->boxed != Type::Float && o->boxed != Type::Double) real = static_cast<double>(whole);
        switch (type_of(ret)) {
            case Type::Boolean: s.z = o->boxed == Type::Boolean && v.z != 0 ? 1 : 0; break;
            case Type::Byte: s.b = static_cast<std::int8_t>(whole); break;
            case Type::Char: s.c = static_cast<char16_t>(whole); break;
            case Type::Short: s.s = static_cast<std::int16_t>(whole); break;
            case Type::Int: s.i = static_cast<std::int32_t>(whole); break;
            case Type::Long: s.j = whole; break;
            case Type::Float: s.f = static_cast<float>(real); break;
            case Type::Double: s.d = real; break;
            default: break;
        }
    }
    delete_local(answer);
    return s;
}

// ---- the world ----

namespace {
Slot ret_int(std::int32_t v) {
    Slot s;
    s.j = 0;
    s.i = v;
    return s;
}
Slot ret_bool(bool v) {
    Slot s;
    s.j = 0;
    s.z = v ? 1 : 0;
    return s;
}
std::u16string text_of(Object* o) { return o == nullptr ? u"null" : o->text; }
std::u16string ascii(std::string_view s) {
    std::u16string out;
    for (char c : s) out += static_cast<char16_t>(c);
    return out;
}
}  // namespace

void install_world(Fake& j) {
    Class& context = j.define("android.content.Context");
    Class& act = j.define("android.app.Activity", "android.content.Context");
    Class& test_activity = j.define("com.example.TestActivity", "android.app.Activity");
    (void)context;
    (void)act;
    j.activity_object = j.make(test_activity);
    j.method(test_activity, "getPackageName", "()Ljava/lang/String;", false, [](Fake& f, Object*, const Slot*) {
        Slot s;
        s.l = f.local(f.make_string(u"com.example.game"));
        return s;
    });

    j.method(*j.find("java.lang.Object"), "hashCode", "()I", false, [](Fake&, Object* self, const Slot*) { return ret_int(static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(self) >> 4)); });

    // what the report's cost lines call: Activity.getSystemService, String(String) and concat, android.graphics.Point and its hashCode
    j.method(act, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", false, [](Fake& f, Object*, const Slot*) {
        Slot s;
        s.l = f.local(f.make(*f.find("java.lang.Object")));
        return s;
    });
    Class& string = *j.find("java.lang.String");
    j.method(string, "<init>", "(Ljava/lang/String;)V", false, [](Fake&, Object* self, const Slot* a) {
        self->text = text_of(Fake::deref(a[0].l));
        return Slot{};
    });
    j.method(string, "concat", "(Ljava/lang/String;)Ljava/lang/String;", false, [](Fake& f, Object* self, const Slot* a) {
        Slot s;
        s.l = f.local(f.make_string(self->text + text_of(Fake::deref(a[0].l))));
        return s;
    });
    Class& graphics_point = j.define("android.graphics.Point");
    j.method(graphics_point, "<init>", "(II)V", false, [](Fake&, Object* self, const Slot* a) {
        self->fields["x"].i = a[0].i;
        self->fields["y"].i = a[1].i;
        return Slot{};
    });
    j.method(graphics_point, "hashCode", "()I", false, [](Fake&, Object* self, const Slot*) { return ret_int(self->fields["x"].i * 32713 + self->fields["y"].i); });
    // two classes of one name, as two class loaders give them: find_class answers the first
    Class& first = j.define("com.example.Twin");
    j.method(first, "one", "()I", false, [](Fake&, Object*, const Slot*) { return ret_int(1); });
    Class& second = j.define("com.example.Twin");
    j.method(second, "two", "()I", false, [](Fake&, Object*, const Slot*) { return ret_int(2); });

    Class& math = j.define("java.lang.Math");
    j.method(math, "abs", "(I)I", true, [](Fake&, Object*, const Slot* a) { return ret_int(a[0].i < 0 ? -a[0].i : a[0].i); });
    j.method(math, "abs", "(J)J", true, [](Fake&, Object*, const Slot* a) {
        Slot s;
        s.j = a[0].j < 0 ? -a[0].j : a[0].j;
        return s;
    });

    // the kit's pattern: static methods with the activity first
    Class& kit = j.define("com.example.Kit");
    j.method(kit, "isDeviceOwner", "(Landroid/app/Activity;)Z", true, [](Fake&, Object* , const Slot* a) { return ret_bool(Fake::deref(a[0].l) != nullptr); });
    j.method(kit, "transferTo", "(Landroid/app/Activity;Ljava/lang/String;)Ljava/lang/String;", true, [](Fake& f, Object*, const Slot* a) {
        Slot s;
        s.l = f.local(f.make_string(u"to " + text_of(Fake::deref(a[1].l))));
        return s;
    });
    j.method(kit, "setVolume", "(Landroid/app/Activity;I)I", true, [](Fake&, Object*, const Slot* a) { return ret_int(a[1].i * 2); });
    j.method(kit, "thermalHeadroom", "(Landroid/content/Context;I)F", true, [](Fake&, Object*, const Slot* a) {
        Slot s;
        s.j = 0;
        s.f = 0.25f * static_cast<float>(a[1].i);
        return s;
    });
    j.method(kit, "unlock", "(Landroid/app/Activity;)V", true, [](Fake&, Object*, const Slot*) { return Slot{}; });

    // every type, echoed
    Class& types = j.define("com.example.Types");
    j.method(types, "otherTwin", "()Ljava/lang/Object;", true, [&second](Fake& f, Object*, const Slot*) {
        Slot s;
        s.l = f.local(f.make(second));
        return s;
    });
    for (const char* d : {"Z", "B", "C", "S", "I", "J", "F", "D", "Ljava/lang/String;", "Ljava/lang/Object;", "[Z", "[B", "[C", "[S", "[I", "[J", "[F", "[D", "[Ljava/lang/String;", "[Ljava/lang/Object;"}) {
        const std::string desc = std::string("(") + d + ")" + d;
        const bool reference = d[0] == 'L' || d[0] == '[';
        j.method(types, "echo", desc, true, [reference](Fake& f, Object*, const Slot* a) {
            Slot s = a[0];
            if (reference) s.l = f.local(Fake::deref(a[0].l));
            return s;
        });
    }
    j.method(types, "all", "(ZBCSIJFDLjava/lang/String;[I[Ljava/lang/String;Ljava/lang/Object;)Ljava/lang/String;", true, [](Fake& f, Object*, const Slot* a) {
        std::u16string out = a[0].z ? u"true" : u"false";
        out += u"," + ascii(std::to_string(a[1].b)) + u"," + std::u16string(1, a[2].c) + u"," + ascii(std::to_string(a[3].s)) + u"," + ascii(std::to_string(a[4].i)) +
               u"," + ascii(std::to_string(a[5].j)) + u"," + ascii(std::to_string(a[6].f)) + u"," + ascii(std::to_string(a[7].d)) + u"," + text_of(Fake::deref(a[8].l));
        Object* ints = Fake::deref(a[9].l);
        out += u",[";
        for (std::size_t i = 0; ints != nullptr && i < ints->elements.size() / 4; ++i) {
            std::int32_t v;
            std::memcpy(&v, ints->elements.data() + i * 4, 4);
            out += (i > 0 ? u" " : u"") + ascii(std::to_string(v));
        }
        out += u"],[";
        Object* strings = Fake::deref(a[10].l);
        for (std::size_t i = 0; strings != nullptr && i < strings->refs.size(); ++i) out += (i > 0 ? u" " : u"") + text_of(strings->refs[i]);
        Object* obj = Fake::deref(a[11].l);
        out += u"]," + (obj == nullptr ? std::u16string(u"null") : ascii(obj->cls->name));
        Slot s;
        s.l = f.local(f.make_string(out));
        return s;
    });
    j.method(types, "fail", "(Ljava/lang/String;)V", true, [](Fake& f, Object*, const Slot* a) {
        std::string m;
        for (char16_t c : text_of(Fake::deref(a[0].l))) m += static_cast<char>(c);
        f.raise("java.lang.IllegalStateException", m);
        return Slot{};
    });
    j.method(types, "slow", "()I", true, [](Fake&, Object*, const Slot*) {
        if (g_slow_hook) g_slow_hook();
        return ret_int(1);
    });
    j.method(types, "objects", "(I)[Ljava/lang/Object;", true, [](Fake& f, Object*, const Slot* a) {
        Ref object = f.load_class("java.lang.Object");
        Ref arr = f.new_array(Type::Object, a[0].i, object);
        f.delete_local(object);
        for (std::int32_t i = 0; i < a[0].i; ++i) Fake::deref(arr)->refs[static_cast<std::size_t>(i)] = f.make(*f.find("com.example.Point"));
        Slot s;
        s.l = arr;
        return s;
    });
    j.method(types, "takeLong", "(J)J", true, [](Fake&, Object*, const Slot* a) { return a[0]; });
    j.method(types, "text", "()Ljava/lang/CharSequence;", true, [](Fake& f, Object*, const Slot*) {
        Slot s;
        s.l = f.local(f.make_string(u"chars"));
        return s;
    });
    // overloads: the most specific of Object, CharSequence and String; String and char[] tie for null
    j.method(types, "pick", "(Ljava/lang/Object;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(1); });
    j.method(types, "pick", "(Ljava/lang/CharSequence;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(2); });
    j.method(types, "pick", "(Ljava/lang/String;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(3); });
    j.method(types, "tie", "(Ljava/lang/String;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(1); });
    j.method(types, "tie", "([C)I", true, [](Fake&, Object*, const Slot*) { return ret_int(2); });
    j.method(types, "context", "(Landroid/content/Context;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(4); });
    j.method(types, "context", "(Landroid/app/Activity;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(5); });
    j.method(types, "objects", "([Ljava/lang/Object;)I", true, [](Fake&, Object*, const Slot* a) {
        Object* o = Fake::deref(a[0].l);
        return ret_int(o == nullptr ? -1 : static_cast<std::int32_t>(o->refs.size()));
    });
    j.method(types, "size", "(Ljava/lang/Object;)I", true, [](Fake&, Object*, const Slot* a) {
        Object* o = Fake::deref(a[0].l);
        return ret_int(o == nullptr ? -1 : o->cls->array && o->cls->component != nullptr ? static_cast<std::int32_t>(o->refs.size()) : 0);
    });
    j.method(types, "covariant", "()Ljava/lang/Object;", true, [](Fake& f, Object*, const Slot*) {  // the bridge
        Slot s;
        s.l = f.local(f.make(*f.find("java.lang.Object")));
        return s;
    });
    j.method(types, "covariant", "()Ljava/lang/String;", true, [](Fake& f, Object*, const Slot*) {
        Slot s;
        s.l = f.local(f.make_string(u"original"));
        return s;
    });
    j.method(types, "arr", "(Ljava/lang/Object;)I", true, [](Fake&, Object*, const Slot*) { return ret_int(2); });
    j.method(types, "arr", "([I)I", true, [](Fake&, Object*, const Slot*) { return ret_int(1); });
    j.method(types, "pointClass", "()Ljava/lang/Class;", true, [](Fake& f, Object*, const Slot*) {
        Slot s;
        s.l = f.local(f.class_object(*f.find("com.example.Point")));
        return s;
    });
    Field& counter = j.field(types, "counter", "I", true);
    counter.value.i = 41;
    Field& label = j.field(types, "label", "Ljava/lang/String;", true);
    label.value.l = j.make_string(u"start");

    Class& point = j.define("com.example.Point");
    j.field(point, "x", "I", false);
    j.method(point, "<init>", "(II)V", false, [](Fake&, Object* self, const Slot* a) {
        self->fields["x"].i = a[0].i;
        self->fields["y"].i = a[1].i;
        return Slot{};
    });
    j.method(point, "<init>", "()V", false, [](Fake&, Object*, const Slot*) { return Slot{}; });
    j.method(point, "waitSum", "()I", false, [](Fake&, Object* self, const Slot*) {
        if (g_slow_hook) g_slow_hook();
        return ret_int(self->fields["x"].i + self->fields["y"].i);
    });
    j.method(point, "self", "()Lcom/example/Point;", false, [](Fake& f, Object* self, const Slot*) {
        Slot s;
        s.l = f.local(self);
        return s;
    });
    j.method(types, "points", "([Lcom/example/Point;)I", true, [](Fake&, Object*, const Slot* a) {
        Object* o = Fake::deref(a[0].l);
        return ret_int(o == nullptr ? -1 : static_cast<std::int32_t>(o->refs.size()));
    });
    j.method(point, "sum", "()I", false, [](Fake&, Object* self, const Slot*) { return ret_int(self->fields["x"].i + self->fields["y"].i); });

    // Java calling back: Runnable, a listener interface, a class that calls it, the shell's JageCallback.send, the UI thread
    Class& runnable = j.define("java.lang.Runnable");
    j.method(runnable, "run", "()V", false, nullptr);
    Class& listener = j.define("com.example.Listener");
    j.method(listener, "onValue", "(ILjava/lang/String;)V", false, nullptr);
    j.method(listener, "answer", "(I)I", false, nullptr);
    j.method(listener, "every", "(ZBCSIJFDLjava/lang/String;Ljava/lang/Object;[I[Ljava/lang/String;)V", false, nullptr);
    j.method(listener, "name", "()Ljava/lang/String;", false, nullptr);
    Class& fire = j.define("com.example.Fire");
    j.method(fire, "fire", "(Lcom/example/Listener;I)I", true, [](Fake& f, Object*, const Slot* a) {
        Object* l = Fake::deref(a[0].l);
        Slot args[2];
        args[0] = ret_int(a[1].i);
        args[1].l = f.local(f.make_string(u"\u00e4\U0001D11E"));
        (void)f.call_method(l, "onValue", "(ILjava/lang/String;)V", args);
        f.delete_local(args[1].l);
        args[0] = ret_int(a[1].i / 2);
        return f.call_method(l, "answer", "(I)I", args);
    });
    j.method(fire, "every", "(Lcom/example/Listener;Ljava/lang/Object;)V", true, [](Fake& f, Object*, const Slot* a) {
        Slot args[12];
        for (Slot& x : args) x.j = 0;
        args[0].z = 1;
        args[1].b = -7;
        args[2].c = u'\u00e4';
        args[3].s = -300;
        args[4].i = 70000;
        args[5].j = 5000000000LL;
        args[6].f = 1.5f;
        args[7].d = 2.25;
        args[8].l = f.local(f.make_string(u"\u00e4\U0001D11E"));
        args[9].l = a[1].l;
        Object* ints = f.make(*f.array_of(nullptr, Type::Int));
        for (std::int32_t v : {1, 2, 3}) {
            unsigned char bytes[4];
            std::memcpy(bytes, &v, 4);
            ints->elements.insert(ints->elements.end(), bytes, bytes + 4);
        }
        args[10].l = f.local(ints);
        Object* words = f.make(*f.array_of(f.find("java.lang.String"), Type::Object));
        words->refs = {f.make_string(u"a"), nullptr, f.make_string(u"c")};
        args[11].l = f.local(words);
        (void)f.call_method(Fake::deref(a[0].l), "every", "(ZBCSIJFDLjava/lang/String;Ljava/lang/Object;[I[Ljava/lang/String;)V", args);
        for (int i : {8, 10, 11}) f.delete_local(args[i].l);
        return Slot{};
    });
    j.method(fire, "name", "(Lcom/example/Listener;)Ljava/lang/String;", true, [](Fake& f, Object*, const Slot* a) {
        return f.call_method(Fake::deref(a[0].l), "name", "()Ljava/lang/String;", nullptr);
    });
    j.method(fire, "run", "(Ljava/lang/Runnable;)V", true, [](Fake& f, Object*, const Slot* a) {
        return f.call_method(Fake::deref(a[0].l), "run", "()V", nullptr);
    });
    Class& shell = j.define("io.jage.shell.JageCallback");
    j.method(shell, "send", "(JLjava/lang/String;[Ljava/lang/Object;)Ljava/lang/Object;", true, [](Fake& f, Object*, const Slot* a) {
        Slot s;
        s.l = f.callbacks ? detail::dispatch_callback(static_cast<std::uint64_t>(a[0].j), a[1].l, a[2].l) : nullptr;
        return s;
    });
    // as Android's: the Runnable runs on the UI thread, a thread Java made; here the call waits for it unless the UI thread waits for a pump
    j.method(test_activity, "runOnUiThread", "(Ljava/lang/Runnable;)V", false, [](Fake& f, Object*, const Slot* a) {
        Object* r = Fake::deref(a[0].l);
        if (f.ui_waits_for_pump) {
            f.ui_threads.emplace_back([&f, r] {
                f.mark_java_thread();
                {
                    std::unique_lock lock(f.ui_mutex);
                    f.ui_pumped_cv.wait(lock, [&f] { return f.ui_pumped; });
                }
                (void)f.call_method(r, "run", "()V", nullptr);
            });
            return Slot{};
        }
        std::thread ui([&f, r] {
            f.mark_java_thread();
            (void)f.call_method(r, "run", "()V", nullptr);
        });
        ui.join();
        return Slot{};
    });
}

}  // namespace jage::platform::java::fake
