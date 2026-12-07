// SPDX-License-Identifier: GPL-3.0-or-later
/* recomp-runtime/d3d_presenter_thread.cpp without Win32: the presenter API
   copies each submit (d3d_presenter_capture.cpp) and a worker thread renders
   it at the next PRESENT. A condition variable replaces the Win32 wake event
   and there is no window message pump. On the Switch the worker runs on core
   1, the guest keeps core 0, and the guest-side PRESENT drives the bring-up
   profiler and stall watcher (profile.cpp). */
#include "d3d_presenter_capture.h"
#include "d3d_presenter_backend.h"
#include "d3d_vblank.h"


#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>


namespace {

struct PresenterThread {
    std::thread::id owner_thread = std::this_thread::get_id();
    std::thread worker;
    std::mutex mutex;
    std::condition_variable changed;
    std::condition_variable wake;
    bool woken = false;  // guarded by mutex
    D3dCapturePacket packets[3];
    unsigned open = 0;
    unsigned front = 0;
    unsigned pending = 0; // Includes the packet executing outside the mutex.
    bool started = false;
    bool shutdown = false;
    RecompD3dPresenterError created = RECOMP_D3D_PRESENTER_OK;
    RecompD3dPresenterError status = RECOMP_D3D_PRESENTER_OK;  // guarded by mutex
    // A copy of status the guest reads on every submit without the mutex.
    std::atomic<RecompD3dPresenterError> status_seen{RECOMP_D3D_PRESENTER_OK};
    RecompD3dPresenterError destroyed = RECOMP_D3D_PRESENTER_OK;
    unsigned draw_declines = 0;
    bool covered = true;
    // Guest visibility indices: ENDs submitted but unresolved, and the latest count.
    // resolved: a count exists, so a pending index can answer with the last one.
    struct Visibility { unsigned pending = 0; uint32_t pixels = 0; bool resolved = false; };
    // RECOMP_VISIBILITY_WAIT=1 makes the guest wait for every result again.
    bool visibility_wait = false;
    std::unordered_map<uint32_t, Visibility> visibility;
    // RECOMP_PERF_COUNTER pacing on the game side, reported once per second.
    bool pacing = false;
    double last_frame_ms = 0.0;
    double frame_max_ms = 0.0;
    double busy_max_ms = 0.0;  // game frame minus its vblank sleeps: the guest's own CPU work
    double busy_total_ms = 0.0;
    unsigned frames = 0u;
    double queue_wait_ms = 0.0;
    uint64_t pacing_start = 0u;
};

uint64_t tickMs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void signal(PresenterThread &thread)
{
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.woken = true;
    }
    thread.wake.notify_one();
}

PresenterThread *active_thread;

RecompD3dPresenterError validate(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr ||
        presenter != reinterpret_cast<RecompD3dPresenter *>(active_thread)) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    return std::this_thread::get_id() == active_thread->owner_thread
        ? RECOMP_D3D_PRESENTER_OK : RECOMP_D3D_PRESENTER_WRONG_THREAD;
}

RecompD3dPresenterError status(PresenterThread &thread)
{
    return thread.status_seen.load(std::memory_order_acquire);
}

void fail(PresenterThread &thread, RecompD3dPresenterError error)
{
    if (error == RECOMP_D3D_PRESENTER_OK) return;
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        if (thread.status == RECOMP_D3D_PRESENTER_OK) {
            thread.status = error;
            thread.status_seen.store(error, std::memory_order_release);
        }
    }
    thread.changed.notify_all();
}

void execute(PresenterThread &thread, RecompD3dPresenter *backend,
    const D3dCapturePacket &packet)
{
    for (size_t i = 0; i < packet.count(); ++i) {
        if (status(thread) != RECOMP_D3D_PRESENTER_OK) break;
        const auto &record = packet.record(i);
        RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
        bool draw = false;
        try {
            switch (record.kind) {
            case D3dCapturePacket::COMMAND: {
                const auto &command = packet.command(i);
                draw = command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW;
                if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) {
                    bool covered = true;
                    error = d3d_backend_draw_coverage(backend, &command.data.draw, &covered);
                    std::lock_guard<std::mutex> lock(thread.mutex);
                    thread.covered = covered;
                } else error = d3d_backend_submit(backend, &command);
                break;
            }
            case D3dCapturePacket::RELEASE:
            case D3dCapturePacket::INVALIDATE:
                error = d3d_backend_release_memory(backend, record.base, record.size,
                    record.kind == D3dCapturePacket::RELEASE);
                break;
            case D3dCapturePacket::REPORT:
                d3d_backend_report_draw_textures();
                break;
            }
        } catch (const std::bad_alloc &) {
            error = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        } catch (...) {
            error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
        if (draw && error != RECOMP_D3D_PRESENTER_OK &&
            error != RECOMP_D3D_PRESENTER_CLOSED) {
            const unsigned declines = ++thread.draw_declines;
            // Report while running; the shutdown total is lost when a probe is killed.
            if ((declines & (declines - 1u)) == 0u) {
                const auto &d = packet.command(i).data.draw;
                std::fprintf(stderr,
                    "recomp d3d presenter: draw declines=%u error=%d fvf=0x%08X"
                    " program=%u prim=%u target=0x%08X fmt=0x%02X %ux%u"
                    " texture=%d fmt=0x%02X\n", declines, static_cast<int>(error),
                    d.fvf, d.program_count, d.primitive_type, d.target.color.data,
                    d.target.color.format_byte, d.target.color.width,
                    d.target.color.height, d.has_texture ? 1 : 0, d.texture.format_byte);
            }
        } else {
            if (error != RECOMP_D3D_PRESENTER_OK &&
                status(thread) == RECOMP_D3D_PRESENTER_OK) {
                std::fprintf(stderr,
                    "recomp d3d presenter: thread failed error=%d kind=%d"
                    " command=%d\n", static_cast<int>(error),
                    static_cast<int>(record.kind),
                    record.kind == D3dCapturePacket::COMMAND
                        ? static_cast<int>(packet.command(i).type) : -1);
            }
            fail(thread, error);
        }
    }
}

// Names the worker's own waits in the backend's per-stage timing (weak: a
// backend without stage timing leaves it unset).
extern "C" __attribute__((weak)) void doa2u_nx_render_stage_set(const char *name);
// The draw adapter's phase timing (d3d8_draw_adapter.c); weak for host tests.
extern "C" __attribute__((weak)) uint64_t recomp_draw_adapter_phase_ns[4];
extern "C" __attribute__((weak)) uint64_t recomp_draw_adapter_draws;
// The runner's guest memory (runtime.c); weak so host tests link without it.
extern "C" __attribute__((weak)) uint8_t *recomp_memory(uint32_t guest_address, size_t width);
void renderStage(const char *name)
{
    if (doa2u_nx_render_stage_set != nullptr) doa2u_nx_render_stage_set(name);
}

// Publishes every resolved query; returns true while one is still pending.
bool resolveVisibility(PresenterThread &thread, RecompD3dPresenter *backend)
{
    for (;;) {
        uint32_t index = 0u, pixels = 0u;
        const auto state = d3d_backend_poll_visibility(backend, &index, &pixels);
        if (state == D3D_BACKEND_VISIBILITY_FAILED) {
            fail(thread, RECOMP_D3D_PRESENTER_HOST_FAILURE);
            return false;
        }
        if (state != D3D_BACKEND_VISIBILITY_READY) return state == D3D_BACKEND_VISIBILITY_PENDING;
        std::lock_guard<std::mutex> lock(thread.mutex);
        const auto found = thread.visibility.find(index);
        if (found != thread.visibility.end() && found->second.pending != 0u) {
            found->second.pixels = pixels;
            found->second.resolved = true;
            --found->second.pending;
        }
    }
}

void run(PresenterThread &thread, RecompD3dPresenterConfig config)
{
    RecompD3dPresenter *backend = nullptr;
    RecompD3dPresenterError created;
    try {
        created = d3d_backend_create(&config, &backend);
    } catch (const std::bad_alloc &) {
        created = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    } catch (...) {
        created = RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.created = created;
        thread.status = created;
        thread.status_seen.store(created, std::memory_order_release);
        thread.started = true;
    }
    thread.changed.notify_all();
    if (created != RECOMP_D3D_PRESENTER_OK) return;

    bool querying = false;
    for (;;) {
        D3dCapturePacket *packet = nullptr;
        {
            std::lock_guard<std::mutex> lock(thread.mutex);
            if (thread.pending != 0) packet = &thread.packets[thread.front];
            else if (thread.shutdown) break;
        }
        if (packet == nullptr) {
            // Resolve queries off the GPU while idle, polling until none remain.
            if (querying) querying = resolveVisibility(thread, backend);
            renderStage("wait for the game");
            std::unique_lock<std::mutex> lock(thread.mutex);
            if (querying) {
                thread.wake.wait_for(lock, std::chrono::milliseconds(1), [&] { return thread.woken; });
            } else {
                thread.wake.wait(lock, [&] { return thread.woken; });
            }
            thread.woken = false;
            continue;
        }
        renderStage("packet");
        execute(thread, backend, *packet);
        packet->clear();
        querying = resolveVisibility(thread, backend);
        {
            std::lock_guard<std::mutex> lock(thread.mutex);
            thread.front = (thread.front + 1) % 3;
            --thread.pending;
        }
        thread.changed.notify_all();
    }
    thread.destroyed = d3d_backend_destroy(&backend);
    std::fprintf(stderr, "recomp d3d presenter thread: draw declines=%u\n",
        thread.draw_declines);
}

double clock_ms()
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* Separates a slow game frame (tick_max_ms high) from a render thread that
   cannot keep up (queue_wait_ms high). */
void notePacing(PresenterThread &thread, double wait_start_ms, double wait_end_ms)
{
    if (thread.last_frame_ms != 0.0) {
        const double frame_ms = wait_start_ms - thread.last_frame_ms;
        const double busy_ms = (std::max)(0.0, frame_ms - recomp_d3d_vblank_wait_ms);
        thread.frame_max_ms = (std::max)(thread.frame_max_ms, frame_ms);
        thread.busy_max_ms = (std::max)(thread.busy_max_ms, busy_ms);
        thread.busy_total_ms += busy_ms;
        ++thread.frames;
    }
    recomp_d3d_vblank_wait_ms = 0.0;
    thread.last_frame_ms = wait_end_ms;
    thread.queue_wait_ms += wait_end_ms - wait_start_ms;
    const uint64_t now = tickMs();
    if (thread.pacing_start == 0u) thread.pacing_start = now;
    if (now - thread.pacing_start < 1000u) return;
    std::fprintf(stderr, "recomp pacing: tick_ms=%llu tick_max_ms=%.1f queue_wait_ms=%.1f "
        "busy_avg_ms=%.1f busy_max_ms=%.1f\n",
        static_cast<unsigned long long>(now), thread.frame_max_ms, thread.queue_wait_ms,
        thread.frames != 0u ? thread.busy_total_ms / thread.frames : 0.0, thread.busy_max_ms);
    thread.pacing_start = now;
    thread.frame_max_ms = 0.0;
    thread.busy_max_ms = 0.0;
    thread.busy_total_ms = 0.0;
    thread.frames = 0u;
    thread.queue_wait_ms = 0.0;
}

RecompD3dPresenterError publish(PresenterThread &thread, bool destroying)
{
    const double wait_start_ms = thread.pacing ? clock_ms() : 0.0;
    std::unique_lock<std::mutex> lock(thread.mutex);
    thread.changed.wait(lock, [&] {
        return thread.pending < 2 ||
            (!destroying && thread.status != RECOMP_D3D_PRESENTER_OK);
    });
    if (thread.pacing) notePacing(thread, wait_start_ms, clock_ms());
    if (!destroying && thread.status != RECOMP_D3D_PRESENTER_OK) return thread.status;
    thread.packets[thread.open].seal();
    thread.open = (thread.open + 1) % 3;
    ++thread.pending;
    lock.unlock();
    signal(thread);
    return RECOMP_D3D_PRESENTER_OK;
}


#ifdef __SWITCH__
extern "C" void doa2u_nx_set_next_thread_core(int core);                            // nx_main.cpp
extern "C" void doa2u_nx_profile_note_present(void);                                // profile.cpp
extern "C" void doa2u_nx_profile_report(uint32_t frames, double wall_ms, int console_row); // profile.cpp
#endif

/* Once a second, the guest's frame rate and draw count, and on the Switch the
   profiler's breakdown of the guest thread (the probe backend reports these
   itself; behind this thread the backend runs elsewhere). */
struct GuestPacing {
    std::chrono::steady_clock::time_point second_start{};
    uint32_t frames = 0u;
    uint64_t presents = 0u;
} guest_pacing;

void notePresent(PresenterThread &thread)
{
    (void)thread;
#ifdef __SWITCH__
    doa2u_nx_profile_note_present();
#endif
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    ++guest_pacing.presents;
    if (guest_pacing.frames++ == 0u) {
        guest_pacing.second_start = now;
        return;
    }
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - guest_pacing.second_start).count();
    if (elapsed_ms < 1000.0) return;
    const uint32_t frames = guest_pacing.frames - 1u;
    std::fprintf(stderr, "recomp performance: present=%llu fps=%.2f frame_ms=%.3f\n",
        static_cast<unsigned long long>(guest_pacing.presents), frames * 1000.0 / elapsed_ms, elapsed_ms / frames);
    const D3dCaptureStats capture = d3d_capture_take_stats();
    const double per_frame_mb = 1.0 / (1048576.0 * frames);
    std::fprintf(stderr, "recomp capture: per frame commands=%.0f copied=%.2fMB (geometry %.2fMB)"
        " resident=%.2fMB direct=%.2fMB stable=%.2fMB\n",
        double(capture.commands) / frames, capture.copied_bytes * per_frame_mb,
        capture.copied_geometry_bytes * per_frame_mb, capture.resident_bytes * per_frame_mb,
        capture.direct_bytes * per_frame_mb, capture.stable_bytes * per_frame_mb);
    if (&recomp_draw_adapter_draws != nullptr && recomp_draw_adapter_phase_ns != nullptr) {
        const double per_frame_ms = 1.0 / (1.0e6 * frames);
        std::fprintf(stderr, "recomp draw adapter: per frame draws=%.0f indices=%.2fms state=%.2fms"
            " stages=%.2fms submit=%.2fms\n", double(recomp_draw_adapter_draws) / frames,
            recomp_draw_adapter_phase_ns[0] * per_frame_ms, recomp_draw_adapter_phase_ns[1] * per_frame_ms,
            recomp_draw_adapter_phase_ns[2] * per_frame_ms, recomp_draw_adapter_phase_ns[3] * per_frame_ms);
        for (unsigned i = 0u; i < 4u; ++i) recomp_draw_adapter_phase_ns[i] = 0u;
        recomp_draw_adapter_draws = 0u;
    }
#ifdef __SWITCH__
    doa2u_nx_profile_report(frames, elapsed_ms, -1);
#endif
    guest_pacing.frames = 1u;
    guest_pacing.second_start = now;
}

} // namespace

RecompD3dPresenterError recomp_d3d_presenter_create(
    const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    if (config == nullptr || presenter == nullptr || config->width == 0 ||
        config->height == 0 ||
        config->color_format != RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM ||
        config->depth_format != RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter != nullptr || active_thread != nullptr) {
        return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
    }
    std::unique_ptr<PresenterThread> thread;
    try {
        thread = std::make_unique<PresenterThread>();
        const char *performance = std::getenv("RECOMP_PERF_COUNTER");
        thread->pacing = performance != nullptr && std::strcmp(performance, "1") == 0;
        const char *wait = std::getenv("RECOMP_VISIBILITY_WAIT");
        thread->visibility_wait = wait != nullptr && std::strcmp(wait, "1") == 0;
        // RECOMP_CAPTURE_COPY_TEXTURES=1 copies textures into each packet again.
        const char *copy = std::getenv("RECOMP_CAPTURE_COPY_TEXTURES");
        D3dCapturePacket::setDirectTextures(copy == nullptr || std::strcmp(copy, "1") != 0);
        // Static vertex and index buffers (the same sampled bytes for 30 frames)
        // stay guest pointers; RECOMP_CAPTURE_COPY_GEOMETRY=1 copies all geometry.
        const char *geometry = std::getenv("RECOMP_CAPTURE_COPY_GEOMETRY");
        const void *guest_base = nullptr;
        if ((geometry == nullptr || std::strcmp(geometry, "1") != 0) && recomp_memory != nullptr) {
            // Only with guest RAM as one host block: compare two far pages.
            const uint8_t *low = recomp_memory(0x1000u, 1u);
            const uint8_t *high = recomp_memory(0x03fff000u, 1u);
            if (low != nullptr && high == low + (0x03fff000u - 0x1000u)) guest_base = low - 0x1000u;
        }
        D3dCapturePacket::setStableGeometry(guest_base, 0x04000000u, 30u);
#ifdef __SWITCH__
        doa2u_nx_set_next_thread_core(1);  // the renderer gets core 1 to itself
#endif
        thread->worker = std::thread(run, std::ref(*thread), *config);
    } catch (const std::bad_alloc &) {
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    } catch (const std::system_error &) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    std::unique_lock<std::mutex> lock(thread->mutex);
    thread->changed.wait(lock, [&] { return thread->started; });
    const auto error = thread->created;
    lock.unlock();
    if (error != RECOMP_D3D_PRESENTER_OK) {
        thread->worker.join();
        return error;
    }
    active_thread = thread.release();
    *presenter = reinterpret_cast<RecompD3dPresenter *>(active_thread);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_submit(
    RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (command == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    if (command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
        // Counted before the worker can resolve it, so a read never sees stale completion.
        try {
            std::lock_guard<std::mutex> lock(thread.mutex);
            ++thread.visibility[command->data.visibility_index].pending;
        } catch (const std::bad_alloc &) {
            return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        }
        error = thread.packets[thread.open].add(*command);
        if (error != RECOMP_D3D_PRESENTER_OK) {
            std::lock_guard<std::mutex> lock(thread.mutex);
            --thread.visibility[command->data.visibility_index].pending;
        }
        return error;
    }
    error = thread.packets[thread.open].add(*command);
    if (thread.pacing) ++recomp_d3d_submit_count;
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (thread.pacing && command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT)
        recomp_d3d_submit_mb = thread.packets[thread.open].bytes() / 1048576.0;
    if (command->type != RECOMP_D3D_PRESENTER_COMMAND_PRESENT) return RECOMP_D3D_PRESENTER_OK;
    error = publish(thread, false);
    D3dCapturePacket::noteFrame();
    notePresent(thread);
    return error;
}

RecompD3dPresenterError recomp_d3d_presenter_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    // 0.7: standing texture bytes live in every packet; the open one drops its own.
    for (size_t i = 0u; i < 3u; ++i) {
        if (i != thread.open) thread.packets[i].dropResident(base, size);
    }
    return thread.packets[thread.open].addRelease(base, size);
}

RecompD3dPresenterError recomp_d3d_presenter_invalidate_textures(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    // 0.7: standing texture bytes live in every packet; the open one drops its own.
    for (size_t i = 0u; i < 3u; ++i) {
        if (i != thread.open) thread.packets[i].dropResident(base, size);
    }
    return thread.packets[thread.open].addInvalidate(base, size);
}

RecompD3dPresenterError recomp_d3d_presenter_flush(RecompD3dPresenter *presenter, bool wait)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (thread.packets[thread.open].count() != 0u) {
        error = publish(thread, false);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
    }
    if (!wait) return RECOMP_D3D_PRESENTER_OK;
    std::unique_lock<std::mutex> lock(thread.mutex);
    thread.changed.wait(lock, [&] { return thread.pending == 0u ||
        thread.status != RECOMP_D3D_PRESENTER_OK; });
    return thread.status;
}

RecompD3dPresenterError recomp_d3d_presenter_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (draw == nullptr || covered == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    RecompD3dPresenterCommand command{};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE;
    command.data.draw = *draw;
    error = recomp_d3d_presenter_submit(presenter, &command);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    error = recomp_d3d_presenter_flush(presenter, true);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    std::lock_guard<std::mutex> lock(active_thread->mutex);
    *covered = active_thread->covered;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_visibility_result(
    RecompD3dPresenter *presenter, uint32_t index, bool *complete, uint32_t *pixels)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (complete == nullptr || pixels == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    auto &thread = *active_thread;
    std::lock_guard<std::mutex> lock(thread.mutex);
    if (thread.status != RECOMP_D3D_PRESENTER_OK) return thread.status;
    const auto found = thread.visibility.find(index);
    if (found == thread.visibility.end()) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    /* DOA2U reads each test right after ending it and spins until it
       completes, which costs the GPU round trip every frame (and up to the
       query timeout in emulators). Once an index has a count, a pending read
       returns the previous one: the flare it drives lags one result. */
    *complete = found->second.pending == 0u || (!thread.visibility_wait && found->second.resolved);
    *pixels = found->second.pixels;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_destroy(RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const auto error = validate(*presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    if (thread.packets[thread.open].count() != 0) publish(thread, true);
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.shutdown = true;
    }
    signal(thread);
    thread.worker.join();
    // A close already reached the owner through PRESENT; report other pending work errors.
    const auto pending = thread.status == RECOMP_D3D_PRESENTER_CLOSED
        ? RECOMP_D3D_PRESENTER_OK : thread.status;
    const auto destroyed = thread.destroyed != RECOMP_D3D_PRESENTER_OK
        ? thread.destroyed : pending;
    delete active_thread;
    active_thread = nullptr;
    *presenter = nullptr;
    return destroyed;
}

void recomp_d3d_presenter_set_immediate_present(bool enabled)
{
    d3d_backend_set_immediate_present(enabled);
}

void recomp_d3d_presenter_report_draw_textures()
{
    if (active_thread == nullptr || std::this_thread::get_id() != active_thread->owner_thread) return;
    auto &thread = *active_thread;
    if (status(thread) == RECOMP_D3D_PRESENTER_OK) {
        fail(thread, thread.packets[thread.open].addReport());
    }
}

/* True when a PRESENT would not wait for the render thread; Swap keeps the
   guest's vblank threads running while this is false (d3d8_adapter.c). */
bool recomp_d3d_presenter_present_ready(RecompD3dPresenter *presenter)
{
    if (validate(presenter) != RECOMP_D3D_PRESENTER_OK) return true;
    PresenterThread &thread = *active_thread;
    std::lock_guard<std::mutex> lock(thread.mutex);
    return thread.pending < 2 || thread.status != RECOMP_D3D_PRESENTER_OK;
}

/* PC Settings' live quality: the Switch picks its scale at boot. */
void recomp_d3d_presenter_set_quality(float scale, uint32_t msaa, bool smaa, float sharpen, bool ao)
{
    d3d_backend_set_quality(scale, msaa, smaa, sharpen, ao);
}

bool recomp_d3d_presenter_quality_live()
{
    return d3d_backend_quality_live();
}

/* PC Settings Display Mode: the console has one fullscreen output. */
void recomp_d3d_presenter_set_display_mode(unsigned mode)
{
    d3d_backend_set_display_mode(mode);
}
