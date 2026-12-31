#include "jage/platform/crash.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>

#include "crash_writer.hpp"
#include "process_stacks.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/core/platform_lacks.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/process.hpp"

#if !defined(JAGE_PLATFORM_LACKS_SIGNALS) && ((JAGE_OS_MACOS && defined(__aarch64__)) || \
    (defined(__linux__) && !defined(__ANDROID__) && (defined(__x86_64__) || defined(__aarch64__))))
#define JAGE_CRASH_CAPTURE 1
#else
#define JAGE_CRASH_CAPTURE 0
#endif
// win32/crash_win32.cpp has the Windows handler; an external platform brings its own reports
#if defined(_WIN32) && defined(_M_X64) && !defined(JAGE_CRASH_EXTERNAL_PLATFORM)
#define JAGE_CRASH_ELSEWHERE 1
#else
#define JAGE_CRASH_ELSEWHERE 0
#endif

#if JAGE_CRASH_CAPTURE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#if JAGE_OS_MACOS
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/ucontext.h>
#else
#include <elf.h>
#include <execinfo.h>
#include <link.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#endif
#endif

namespace jage::platform {
namespace {

using namespace crash_detail;

#if JAGE_CRASH_CAPTURE

const char* base_name(const char* path) {
    const char* name = path;
    for (const char* p = path; *p != '\0'; ++p)
        if (*p == '/') name = p + 1;
    return name;
}

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
constexpr std::size_t kSignalCount = sizeof kSignals / sizeof kSignals[0];
constexpr std::size_t kAltStackBytes = std::size_t{64} << 10;
constexpr unsigned kBoundSeconds = 5;

struct State {
    std::atomic<bool> armed{false};
    std::atomic<int> entered{0}, written{0};
    bool resident[kSignalCount] = {};
    struct sigaction previous[kSignalCount] = {};
    char path[1024] = {}, temp[1040] = {};
    char executable[kNameBytes] = {};
    char folder[900] = {};  // a report's; `path` is made of it when one is written
};

State g;
std::atomic<bool> g_thread_stacks{false};
constinit thread_local void* t_alt_stack = nullptr;

std::size_t signal_index(int sig) {
    for (std::size_t i = 0; i < kSignalCount; ++i)
        if (kSignals[i] == sig) return i;
    return 0;
}

void set_executable_name() {
    if (g.executable[0] != '\0') return;
    const std::string exe = executable_path();
    const std::string_view name = file_name(exe);
    safe_token(g.executable, sizeof g.executable, name.data(), name.size());
}

#if JAGE_OS_MACOS

constexpr std::uintptr_t kAddressMask = (std::uintptr_t{1} << 47) - 1;
constexpr std::size_t kImageSlots = 2048;

struct ImageSlot {
    std::atomic<std::uintptr_t> base{0};
    std::uintptr_t end = 0;
    char name[kNameBytes] = {};
    std::uint8_t id[16] = {};
    std::size_t id_size = 0;
};

ImageSlot g_images[kImageSlots];
std::atomic<std::size_t> g_image_count{0};
std::mutex g_image_gate;
std::once_flag g_images_watched;

void image_added(const mach_header* header, intptr_t) {
    if (header == nullptr || header->magic != MH_MAGIC_64) return;
    mach_header_64 head{};
    std::memcpy(&head, header, sizeof head);
    const auto* at = reinterpret_cast<const char*>(header) + sizeof head;
    std::uint64_t text_size = 0;
    std::uint8_t uuid[16] = {};
    bool has_uuid = false;
    for (std::uint32_t i = 0; i < head.ncmds; ++i) {
        load_command command{};
        std::memcpy(&command, at, sizeof command);
        if (command.cmd == LC_SEGMENT_64) {
            segment_command_64 segment{};
            std::memcpy(&segment, at, sizeof segment);
            if (std::strncmp(segment.segname, "__TEXT", sizeof segment.segname) == 0) text_size = segment.vmsize;
        } else if (command.cmd == LC_UUID) {
            uuid_command id{};
            std::memcpy(&id, at, sizeof id);
            std::memcpy(uuid, id.uuid, sizeof uuid);
            has_uuid = true;
        }
        if (command.cmdsize == 0) break;
        at += command.cmdsize;
    }
    if (text_size == 0) return;
    Dl_info info{};
    const char* path = ::dladdr(header, &info) != 0 && info.dli_fname != nullptr ? info.dli_fname : "";
    const std::lock_guard lock(g_image_gate);
    const std::size_t count = g_image_count.load(std::memory_order_relaxed);
    std::size_t slot = count;
    for (std::size_t i = 0; i < count; ++i)
        if (g_images[i].base.load(std::memory_order_relaxed) == 0) { slot = i; break; }
    if (slot == kImageSlots) return;
    ImageSlot& s = g_images[slot];
    const auto base = reinterpret_cast<std::uintptr_t>(header);
    s.end = base + text_size;
    const char* name = base_name(path);
    safe_token(s.name, sizeof s.name, name, std::strlen(name));
    std::memcpy(s.id, uuid, sizeof uuid);
    s.id_size = has_uuid ? sizeof uuid : 0;
    s.base.store(base, std::memory_order_release);
    if (slot == count) g_image_count.store(count + 1, std::memory_order_release);
}

void image_removed(const mach_header* header, intptr_t) {
    const std::lock_guard lock(g_image_gate);
    const auto base = reinterpret_cast<std::uintptr_t>(header);
    const std::size_t count = g_image_count.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < count; ++i)
        if (g_images[i].base.load(std::memory_order_relaxed) == base) g_images[i].base.store(0, std::memory_order_release);
}

void watch_images() {
    std::call_once(g_images_watched, [] {
        _dyld_register_func_for_add_image(&image_added);
        _dyld_register_func_for_remove_image(&image_removed);
    });
}

// Module indices of every pc from the image table; async-signal-safe.
std::size_t resolve(const std::uintptr_t* pcs, std::size_t count, Module* modules, std::int32_t* of, std::uint64_t* offsets) {
    std::size_t used = 0;
    const std::size_t images = g_image_count.load(std::memory_order_acquire);
    for (std::size_t f = 0; f < count; ++f) {
        of[f] = -1;
        offsets[f] = pcs[f];
        for (std::size_t i = 0; i < images; ++i) {
            const std::uintptr_t base = g_images[i].base.load(std::memory_order_acquire);
            if (base == 0 || pcs[f] < base || pcs[f] >= g_images[i].end) continue;
            std::size_t m = 0;
            while (m < used && modules[m].base != base) ++m;
            if (m == used) {
                if (used == kMaxModules) break;
                modules[m].base = base;
                std::memcpy(modules[m].name, g_images[i].name, sizeof modules[m].name);
                std::memcpy(modules[m].id, g_images[i].id, sizeof g_images[i].id);
                modules[m].id_size = g_images[i].id_size;
                ++used;
            }
            of[f] = static_cast<std::int32_t>(m);
            offsets[f] = pcs[f] - base;
            break;
        }
    }
    return used;
}

std::uintptr_t context_pc(void* context) {
    const auto* uc = static_cast<const ucontext_t*>(context);
    return static_cast<std::uintptr_t>(__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss)) & kAddressMask;
}

bool read_words(std::uintptr_t at, std::uintptr_t (&out)[2]) {
    mach_vm_size_t got = 0;
    return ::mach_vm_read_overwrite(mach_task_self(), at, sizeof out, reinterpret_cast<mach_vm_address_t>(&out[0]), &got) == KERN_SUCCESS && got == sizeof out;
}

// The faulting thread's stack from its signal context by its frame records; async-signal-safe.
std::size_t collect(void* context, std::uintptr_t* pcs) {
    const auto* uc = static_cast<const ucontext_t*>(context);
    std::size_t n = 0;
    pcs[n++] = context_pc(context);
    const std::uintptr_t lr = static_cast<std::uintptr_t>(__darwin_arm_thread_state64_get_lr(uc->uc_mcontext->__ss)) & kAddressMask;
    std::uintptr_t fp = static_cast<std::uintptr_t>(__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss));
    std::uintptr_t record[2] = {};
    const bool first = fp != 0 && (fp & 7) == 0 && read_words(fp, record);
    if (lr != 0 && (!first || (record[1] & kAddressMask) != lr)) pcs[n++] = lr;
    while (first && n < kMaxFrames && fp != 0) {
        if ((fp & 7) != 0 || !read_words(fp, record)) break;
        const std::uintptr_t ret = record[1] & kAddressMask;
        if (ret == 0) break;
        pcs[n++] = ret;
        const std::uintptr_t next = record[0];
        if (next <= fp || next - fp > (std::uintptr_t{8} << 20)) break;
        fp = next;
    }
    return n;
}

void thread_identity(std::uint64_t& id, char* name, std::size_t capacity) {
    (void)::pthread_threadid_np(nullptr, &id);
    char raw[64] = {};
    (void)::pthread_getname_np(::pthread_self(), raw, sizeof raw);
    safe_token(name, capacity, raw, sizeof raw);
}

#else

struct Lookup {
    const std::uintptr_t* pcs;
    std::size_t count, used;
    Module* modules;
    std::int32_t* of;
    std::uint64_t* offsets;
};

void build_id(const dl_phdr_info* info, Module& out) {
    for (ElfW(Half) i = 0; i < info->dlpi_phnum && out.id_size == 0; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_NOTE) continue;
        const auto* at = reinterpret_cast<const std::uint8_t*>(info->dlpi_addr + ph.p_vaddr);
        const std::size_t align = ph.p_align == 8 ? 8 : 4;
        std::size_t left = ph.p_memsz;
        while (left >= 12) {
            std::uint32_t note[3];
            std::memcpy(note, at, sizeof note);
            const std::size_t name_size = (note[0] + align - 1) / align * align, desc_size = (note[1] + align - 1) / align * align;
            if (name_size > left - 12 || desc_size > left - 12 - name_size) break;
            if (note[2] == NT_GNU_BUILD_ID && note[0] == 4 && std::memcmp(at + 12, "GNU", 4) == 0) {
                out.id_size = std::min<std::size_t>(note[1], kIdBytes);
                std::memcpy(out.id, at + 12 + name_size, out.id_size);
                break;
            }
            at += 12 + name_size + desc_size;
            left -= 12 + name_size + desc_size;
        }
    }
}

int find_modules(dl_phdr_info* info, std::size_t, void* data) {
    auto& l = *static_cast<Lookup*>(data);
    std::uintptr_t low = UINTPTR_MAX;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i)
        if (info->dlpi_phdr[i].p_type == PT_LOAD) low = std::min<std::uintptr_t>(low, info->dlpi_phdr[i].p_vaddr & ~std::uintptr_t{4095});
    if (low == UINTPTR_MAX) return 0;
    const std::uintptr_t base = info->dlpi_addr + low;
    std::size_t m = l.used;
    for (std::size_t f = 0; f < l.count; ++f) {
        if (l.of[f] != -1) continue;
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            const std::uintptr_t start = info->dlpi_addr + ph.p_vaddr;
            if (ph.p_type != PT_LOAD || (ph.p_flags & PF_X) == 0 || l.pcs[f] < start || l.pcs[f] - start >= ph.p_memsz) continue;
            if (m == l.used) {
                if (l.used == kMaxModules) return 0;
                Module& out = l.modules[m];
                out.base = base;
                const bool main_program = info->dlpi_name == nullptr || info->dlpi_name[0] == '\0';
                const char* name = main_program ? g.executable : base_name(info->dlpi_name);
                safe_token(out.name, sizeof out.name, name, std::strlen(name));
                build_id(info, out);
                ++l.used;
            }
            l.of[f] = static_cast<std::int32_t>(m);
            l.offsets[f] = l.pcs[f] - base;
            break;
        }
    }
    return 0;
}

std::size_t resolve(const std::uintptr_t* pcs, std::size_t count, Module* modules, std::int32_t* of, std::uint64_t* offsets) {
    for (std::size_t f = 0; f < count; ++f) {
        of[f] = -1;
        offsets[f] = pcs[f];
    }
    Lookup lookup{pcs, count, 0, modules, of, offsets};
    (void)::dl_iterate_phdr(&find_modules, &lookup);
    return lookup.used;
}

std::uintptr_t context_pc(void* context) {
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__x86_64__)
    return static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#else
    return static_cast<std::uintptr_t>(uc->uc_mcontext.pc);
#endif
}

// The unwinder from the handler through the signal frame, kept from the faulting pc on.
std::size_t collect(void* context, std::uintptr_t* pcs) {
    const std::uintptr_t pc = context_pc(context);
    void* raw[kMaxFrames + 32];
    const int got = ::backtrace(raw, static_cast<int>(kMaxFrames + 32));
    std::size_t n = 0;
    for (int i = 0; i < got; ++i) {
        if (n == 0 && reinterpret_cast<std::uintptr_t>(raw[i]) != pc) continue;
        if (n == kMaxFrames) break;
        pcs[n++] = reinterpret_cast<std::uintptr_t>(raw[i]);
    }
    if (n == 0) pcs[n++] = pc;
    return n;
}

void thread_identity(std::uint64_t& id, char* name, std::size_t capacity) {
    id = static_cast<std::uint64_t>(::syscall(SYS_gettid));
    char raw[17] = {};
    (void)::prctl(PR_GET_NAME, raw);
    safe_token(name, capacity, raw, 16);
}

#endif

bool write_file(const char* data, std::size_t size) {
    const int fd = ::open(g.temp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    std::size_t done = 0;
    while (done < size) {
        const ssize_t wrote = ::write(fd, data + done, size - done);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) break;
        done += static_cast<std::size_t>(wrote);
    }
    (void)::close(fd);
    return done == size && ::rename(g.temp, g.path) == 0;
}

// once, after the last write: a slow disk must not use up the handler's bound before the whole stack is in the file
void sync_file() {
    const int fd = ::open(g.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    (void)::fsync(fd);
    (void)::close(fd);
}

#if JAGE_OS_MACOS

}  // namespace
Memory crash_detail::memory_now() noexcept {
    Memory now;
    const mach_port_t host = ::mach_host_self();
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (::host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS)
        now.free = (std::uint64_t{vm.free_count} + vm.inactive_count) * vm_kernel_page_size;
    task_vm_info_data_t task{};
    count = TASK_VM_INFO_COUNT;
    if (::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&task), &count) == KERN_SUCCESS) now.used = task.phys_footprint;
    return now;
}
namespace {

#else

std::size_t read_some(const char* path, char* out, std::size_t capacity) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    std::size_t size = 0;
    while (size < capacity) {
        const ssize_t got = ::read(fd, out + size, capacity - size);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        size += static_cast<std::size_t>(got);
    }
    (void)::close(fd);
    return size;
}

std::uint64_t number_after(std::string_view text, std::size_t at) {
    while (at < text.size() && text[at] == ' ') ++at;
    std::uint64_t v = 0;
    for (; at < text.size() && text[at] >= '0' && text[at] <= '9'; ++at) v = v * 10 + static_cast<std::uint64_t>(text[at] - '0');
    return v;
}

}  // namespace
Memory crash_detail::memory_now() noexcept {
    Memory now;
    char data[2048];
    std::string_view text(data, read_some("/proc/meminfo", data, sizeof data));
    constexpr std::string_view available = "MemAvailable:";
    if (const std::size_t at = text.find(available); at != std::string_view::npos) now.free = number_after(text, at + available.size()) << 10;
    text = std::string_view(data, read_some("/proc/self/statm", data, sizeof data));
    if (const std::size_t at = text.find(' '); at != std::string_view::npos) now.used = number_after(text, at) * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    return now;
}
namespace {

#endif

// <folder>/<UTC time>-<role>-<process>.new.txt, and the folders above it
void name_report(std::int64_t seconds) {
    Writer w{g.path, sizeof g.path - 1};
    w.text(g.folder);
    w.put('/');
    for (std::size_t i = 1; i < w.size; ++i) {
        if (g.path[i] != '/') continue;
        g.path[i] = '\0';
        (void)::mkdir(g.path, 0700);
        g.path[i] = '/';
    }
    report_file_name(w, seconds, g_record.role, static_cast<std::uint64_t>(::getpid()));
    g.path[w.size] = '\0';
    std::memcpy(g.temp, g.path, w.size);
    std::memcpy(g.temp + w.size, ".tmp", 5);
}

// Without `lookup` every frame stays an absolute address, so the loader is never asked; `rest` adds a report's memory and lines.
void write_record(const Fault& fault, const std::uintptr_t* pcs, std::size_t count, bool lookup, bool rest) {
    Stack stack;
    stack.unresolved(pcs, count);
    if (lookup) stack.used = resolve(pcs, count, stack.modules, stack.of, stack.offsets);
    const Memory memory = rest ? memory_now() : Memory{};
    if (const std::size_t size = write_text(fault, stack, rest ? &memory : nullptr); size != 0) (void)write_file(g_record.buffer, size);
}

// The bound on the handler's own work: SIGALRM's default action ends the process when the loader or the unwinder never returns.
struct Bound {
    struct sigaction alarm_before{};
    sigset_t mask_before{};
    unsigned left = 0;
};

void bound_start(Bound& b) {
    struct sigaction ends{};
    ends.sa_handler = SIG_DFL;
    sigemptyset(&ends.sa_mask);
    (void)::sigaction(SIGALRM, &ends, &b.alarm_before);
    sigset_t alarm_only;
    sigemptyset(&alarm_only);
    sigaddset(&alarm_only, SIGALRM);
    (void)::pthread_sigmask(SIG_UNBLOCK, &alarm_only, &b.mask_before);
    b.left = ::alarm(kBoundSeconds);
}

void bound_end(const Bound& b) {
    (void)::alarm(0);
    (void)::sigaction(SIGALRM, &b.alarm_before, nullptr);
    (void)::pthread_sigmask(SIG_SETMASK, &b.mask_before, nullptr);
    if (b.left != 0) (void)::alarm(b.left);
}

// A signal another process or thread sent, which the action this one replaced ignored; abort() ends the process whatever SIGABRT's action is.
bool ignored_before(int sig, const siginfo_t* info) {
    const struct sigaction& previous = g.previous[signal_index(sig)];
    if (sig == SIGABRT || (previous.sa_flags & SA_SIGINFO) != 0 || previous.sa_handler != SIG_IGN) return false;
#if JAGE_OS_MACOS
    return info == nullptr || info->si_code <= 0 || info->si_code == SI_USER || info->si_code == SI_QUEUE;
#else
    return info == nullptr || info->si_code <= 0;
#endif
}

void forward(int sig, siginfo_t* info, void* context) {
    const struct sigaction& previous = g.previous[signal_index(sig)];
    if ((previous.sa_flags & SA_SIGINFO) != 0 && previous.sa_sigaction != nullptr) {
        previous.sa_sigaction(sig, info, context);
        return;
    }
    if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN && previous.sa_handler != nullptr) {
        previous.sa_handler(sig);
        return;
    }
    struct sigaction fallback{};
    fallback.sa_handler = SIG_DFL;
    sigemptyset(&fallback.sa_mask);
    (void)::sigaction(sig, &fallback, nullptr);
    (void)::raise(sig);
}

void on_signal(int sig, siginfo_t* info, void* context) {
    const int saved = errno;
    if (ignored_before(sig, info)) {
        errno = saved;
        return;
    }
    if (g.armed.load(std::memory_order_acquire)) {
        if (g.entered.exchange(1, std::memory_order_acq_rel) == 0) {
            Bound bound;
            bound_start(bound);
            std::uintptr_t pcs[kMaxFrames];
            pcs[0] = context_pc(context);
            timespec now{};
            (void)::clock_gettime(CLOCK_REALTIME, &now);
            Fault fault;
            fault.seconds = now.tv_sec;
            fault.number = static_cast<std::uint64_t>(sig);
            fault.signal = kSignalNames[signal_index(sig)];
            fault.code = info != nullptr ? info->si_code : 0;
            fault.address = info != nullptr && sig != SIGABRT && sig != SIGSYS ? reinterpret_cast<std::uintptr_t>(info->si_addr) : 0;
            fault.process = static_cast<std::uint64_t>(::getpid());
            char thread_name[kNameBytes];
            thread_identity(fault.thread, thread_name, sizeof thread_name);
            fault.thread_name = thread_name;
            if (g_record.report) name_report(fault.seconds);
#if !JAGE_OS_MACOS
            write_record(fault, pcs, 1, false, false);
#endif
            write_record(fault, pcs, 1, true, false);
            const std::size_t count = collect(context, pcs);
            if (count > 1) write_record(fault, pcs, count, true, false);
            if (g_record.report) write_record(fault, pcs, count, true, true);
            finish_logs();  // before the flush: a slow disk must not take the log's end with it
            sync_file();
            g.armed.store(false, std::memory_order_release);
            g.written.store(1, std::memory_order_release);
            bound_end(bound);
        } else {
            const timespec nap{0, 50'000'000};
            for (int i = 0; i < 200 && g.written.load(std::memory_order_acquire) == 0; ++i) (void)::nanosleep(&nap, nullptr);
        }
    } else if (detail::logs_open()) {
        Bound bound;
        bound_start(bound);
        finish_logs();
        bound_end(bound);
    }
    errno = saved;
    forward(sig, info, context);
}

#if JAGE_STACK_REQUESTS
char g_stacks_path[1024] = {};

// The thread that is asked writes its own line; the watching process takes the file apart.
void on_stack_request(int, siginfo_t*, void* context) {
    const int saved = errno;
    std::uintptr_t pcs[kMaxFrames];
    const std::size_t count = collect(context, pcs);
    char line[kMaxFrames * 19 + 32];
    Writer w{line, sizeof line};
    w.decimal(static_cast<std::uint64_t>(::syscall(SYS_gettid)));
    for (std::size_t i = 0; i < count; ++i) {
        w.put(' ');
        w.hex(pcs[i]);
    }
    w.put('\n');
    if (const int fd = ::open(g_stacks_path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600); fd >= 0) {
        (void)!::write(fd, line, w.size);
        (void)::close(fd);
    }
    errno = saved;
}
#endif

bool give_stack(void*& mapping) {
    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    void* memory = ::mmap(nullptr, kAltStackBytes + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) return false;
    (void)::mprotect(memory, page, PROT_NONE);
    stack_t stack{};
    stack.ss_sp = static_cast<char*>(memory) + page;
    stack.ss_size = kAltStackBytes;
    if (::sigaltstack(&stack, nullptr) != 0) {
        (void)::munmap(memory, kAltStackBytes + page);
        return false;
    }
    mapping = memory;
    return true;
}

bool has_alt_stack() {
    stack_t current{};
    return ::sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE) == 0 && current.ss_size != 0;
}

#endif

}  // namespace

#if JAGE_STACK_REQUESTS
// past the real-time signals the C library and the .NET runtime take
int detail::stack_request_signal() noexcept { return SIGRTMIN + 7; }

void detail::answer_stack_requests() noexcept {
    std::string path;
    if (g_stacks_path[0] != '\0' || !get_env("JAGE_STACKS_FILE", path) || path.empty() || path.size() >= sizeof g_stacks_path) return;
    std::memcpy(g_stacks_path, path.data(), path.size());
    void* warm[2];
    (void)::backtrace(warm, 2);
    struct sigaction action{};
    action.sa_sigaction = &on_stack_request;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&action.sa_mask);
    (void)::sigaction(stack_request_signal(), &action, nullptr);
}
#endif

#if JAGE_CRASH_CAPTURE

bool crash_capture_available() noexcept { return true; }
bool crash_report_available() noexcept { return true; }

namespace {

bool g_for_logs = false;  // under gate()

// the handlers and the stacks; gate() held
bool take_signals() {
    static void* main_stack = nullptr;
    if (main_stack == nullptr && !has_alt_stack()) (void)give_stack(main_stack);
    struct sigaction action{};
    action.sa_sigaction = &on_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (const int sig : kSignals) sigaddset(&action.sa_mask, sig);
    bool installed[kSignalCount] = {};
    for (std::size_t i = 0; i < kSignalCount; ++i) {
        if (g.resident[i]) continue;
        if (::sigaction(kSignals[i], &action, &g.previous[i]) != 0) {
            for (std::size_t j = 0; j < i; ++j)
                if (installed[j] && ::sigaction(kSignals[j], &g.previous[j], nullptr) == 0) g.resident[j] = false;
            return false;
        }
        g.resident[i] = installed[i] = true;
    }
    g_thread_stacks.store(true, std::memory_order_release);
    return true;
}

void leave_signals() noexcept {
    g_thread_stacks.store(false, std::memory_order_release);
    for (std::size_t i = 0; i < kSignalCount; ++i) {
        struct sigaction now{};
        if (!g.resident[i] || ::sigaction(kSignals[i], nullptr, &now) != 0) continue;
        if ((now.sa_flags & SA_SIGINFO) != 0 && now.sa_sigaction == &on_signal && ::sigaction(kSignals[i], &g.previous[i], nullptr) == 0) g.resident[i] = false;
    }
}

// the state is set and gate() held
bool arm() {
    set_executable_name();
#if JAGE_OS_MACOS
    watch_images();
#else
    void* warm[2];
    (void)::backtrace(warm, 2);
#endif
    if (!take_signals()) return false;
    g.entered.store(0, std::memory_order_release);
    g.written.store(0, std::memory_order_release);
    g.armed.store(true, std::memory_order_release);
    return true;
}

}  // namespace

std::vector<std::string> crash_detail::person_names() {
    std::vector<std::string> names;
    std::vector<char> buffer(16384);
    struct ::passwd pw{};
    struct ::passwd* found = nullptr;
    if (::getpwuid_r(::getuid(), &pw, buffer.data(), buffer.size(), &found) == 0 && found != nullptr) {
        if (pw.pw_name != nullptr) names.emplace_back(pw.pw_name);
        const std::string_view full(pw.pw_gecos != nullptr ? pw.pw_gecos : "");
        add_full_name(names, full.substr(0, full.find(',')));
    }
    names.emplace_back(file_name(user_home_directory()));
    return names;
}

bool install_crash_capture(std::string_view path, const CrashIdentity& identity) {
    const std::lock_guard lock(gate());
    if (g.armed.load(std::memory_order_acquire) && !g_record.report) return false;
    if (path.empty() || path.size() >= sizeof g.path - 8 || path.find('\0') != std::string_view::npos || !fits(identity)) return false;
    g.armed.store(false, std::memory_order_release);
    std::memcpy(g.path, path.data(), path.size());
    g.path[path.size()] = '\0';
    std::memcpy(g.temp, path.data(), path.size());
    std::memcpy(g.temp + path.size(), ".tmp", 5);
    begin(identity);
    return arm();
}

bool install_crash_report(const CrashReportStart& start) {
    const std::lock_guard lock(gate());
    if ((g.armed.load(std::memory_order_acquire) && !g_record.report) || !fits(start, sizeof g.folder)) return false;
    g.armed.store(false, std::memory_order_release);
    std::memcpy(g.folder, start.folder.data(), start.folder.size());
    g.folder[start.folder.size()] = '\0';
    begin(start);
    return arm();
}

void remove_crash_capture() noexcept {
    const std::lock_guard lock(gate());
    g.armed.store(false, std::memory_order_release);
    end();
    if (!g_for_logs) leave_signals();
}

void detail::crash_watch_logs(bool on) noexcept {
    // a sanitizer's runtime answers a fault itself and calls the log's end at its own
    if (!core::build_sanitizer().empty()) return;
    const std::lock_guard lock(gate());
    g_for_logs = on;
    if (on) (void)take_signals();
    else if (!g.armed.load(std::memory_order_acquire)) leave_signals();
}

bool crash_capture_armed() noexcept { return g.armed.load(std::memory_order_acquire); }

bool crash_module_of(const void* address, CrashModule& out, std::uint64_t& offset) {
    {
        const std::lock_guard lock(gate());
        set_executable_name();
    }
#if JAGE_OS_MACOS
    watch_images();
#endif
    const std::uintptr_t pc = reinterpret_cast<std::uintptr_t>(address);
    Module modules[1];
    std::int32_t of[1];
    std::uint64_t offsets[1];
    if (resolve(&pc, 1, modules, of, offsets) == 0 || of[0] != 0) return false;
    out.name = modules[0].name;
    static constexpr char digits[] = "0123456789abcdef";
    out.id.clear();
    for (std::size_t i = 0; i < modules[0].id_size; ++i) {
        out.id += digits[modules[0].id[i] >> 4];
        out.id += digits[modules[0].id[i] & 15];
    }
    offset = offsets[0];
    return true;
}

void detail::crash_thread_started() noexcept {
    if (!g_thread_stacks.load(std::memory_order_acquire) || t_alt_stack != nullptr || has_alt_stack()) return;
    (void)give_stack(t_alt_stack);
}

void detail::crash_thread_ending() noexcept {
    if (t_alt_stack == nullptr) return;
    stack_t off{};
    off.ss_flags = SS_DISABLE;
    (void)::sigaltstack(&off, nullptr);
    (void)::munmap(t_alt_stack, kAltStackBytes + static_cast<std::size_t>(::sysconf(_SC_PAGESIZE)));
    t_alt_stack = nullptr;
}

void detail::crash_thread_named(std::string_view) noexcept {}

#elif !JAGE_CRASH_ELSEWHERE

bool crash_capture_available() noexcept { return false; }
bool crash_report_available() noexcept { return false; }
bool install_crash_capture(std::string_view, const CrashIdentity&) { return false; }
bool install_crash_report(const CrashReportStart&) { return false; }
std::vector<std::string> crash_detail::person_names() { return {}; }
Memory crash_detail::memory_now() noexcept { return {}; }
void remove_crash_capture() noexcept {}
void detail::crash_watch_logs(bool) noexcept {}
bool crash_capture_armed() noexcept { return false; }
bool crash_module_of(const void*, CrashModule&, std::uint64_t&) { return false; }
void detail::crash_thread_started() noexcept {}
void detail::crash_thread_ending() noexcept {}
void detail::crash_thread_named(std::string_view) noexcept {}

#endif

namespace {

bool parse(std::string_view text, CrashRecord& out) {
    Lines lines{text};
    std::string_view line, f[3];
    if (!lines.next(line) || line != "jage-crash 1") return false;
    if (!lines.next(line) || !split(line, "build", f, 1) || !token(f[0], kIdentityBytes)) return false;
    out.build = f[0];
    if (!lines.next(line) || !split(line, "engine", f, 1) || !token(f[0], kIdentityBytes)) return false;
    out.engine = f[0];
    if (!lines.next(line) || !split(line, "platform", f, 1) || !token(f[0], kIdentityBytes)) return false;
    out.platform = f[0];
    if (!lines.next(line) || !split(line, "time", f, 1) || !number(f[0], out.time)) return false;
    if (!lines.next(line) || !split(line, "signal", f, 2) || !number(f[0], out.number) ||
        std::find(std::begin(kSignalNames), std::end(kSignalNames), f[1]) == std::end(kSignalNames)) return false;
    out.signal = f[1];
    if (!lines.next(line) || !split(line, "code", f, 1) || !number(f[0], out.code)) return false;
    if (!lines.next(line) || !split(line, "address", f, 1) || !number(f[0], out.address, 16)) return false;
    if (!lines.next(line) || !split(line, "thread", f, 2) || !number(f[0], out.thread_id) || !token(f[1], kNameBytes - 1)) return false;
    out.thread = f[1] == "-" ? std::string() : std::string(f[1]);
    while (lines.next(line) && line.starts_with("module ")) {
        std::size_t index = 0;
        if (!split(line, "module", f, 3) || !number(f[0], index) || index != out.modules.size() || index == kMaxModules ||
            !token(f[1], kNameBytes - 1) || (f[2] != "-" && (!hex_digits(f[2]) || f[2].size() % 2 != 0 || f[2].size() > 2 * kIdBytes))) return false;
        out.modules.push_back({std::string(f[1]), f[2] == "-" ? std::string() : std::string(f[2])});
    }
    do {
        if (line == "end") break;
        std::int32_t module = 0;
        std::uint64_t offset = 0;
        if (out.frames.size() == kMaxFrames || !split(line, "frame", f, 2) || !number(f[0], module) || module < -1 ||
            module >= static_cast<std::int32_t>(out.modules.size()) || !number(f[1], offset, 16)) return false;
        out.frames.push_back({module, offset});
    } while (lines.next(line));
    return line == "end" && !out.frames.empty() && lines.text.empty();
}

}  // namespace

bool take_crash_record(std::string_view path, CrashRecord& out) {
    out = {};
    const std::string file(path), temp = file + ".tmp";
    const bool linked = is_link(file);
    if (!linked && !exists(file)) {
        if (is_link(temp) || exists(temp)) (void)remove_file(temp);
        return false;
    }
    std::vector<std::uint8_t> bytes;
    const bool read = !linked && read_file_below(parent_path(file), file_name(file), 65536, bytes);
    (void)remove_file(file);
    if (is_link(temp) || exists(temp)) (void)remove_file(temp);
    if (!read || !parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out)) {
        out = {};
        return false;
    }
    return true;
}

#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
void deliberate_native_fault() noexcept {
    volatile std::uintptr_t where = 16;
    *reinterpret_cast<volatile int*>(where) = 1;
}

}  // namespace jage::platform
