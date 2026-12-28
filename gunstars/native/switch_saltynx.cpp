/* SaltyNX FPS support for the Switch build.
 *
 * SaltyNX gives homebrew programs a 4 KiB shared page. Status Monitor Overlay
 * (and forks such as Horizon OC Monitor) reads the 174-byte NX-FPS block in that
 * page: magic 0x465053, FPS, average FPS, frame time ticks, resolution and an
 * alive flag. SaltyNX cannot load its NX-FPS plugin into an .nro, so this file
 * writes the block itself. Without SaltyNX the named port is missing and this
 * file does nothing.
 *
 * Protocol and block layout: masagrator/SaltyNX and Status-Monitor-Overlay.
 * This implementation is MIT licensed, like the rest of Gunstars.
 */
#include "switch_saltynx.h"

#ifdef __SWITCH__
#include <switch.h>

#include <cstdio>
#include <cstring>

namespace {

constexpr uint32_t kFpsMagic = 0x465053;                 // "SPF"
constexpr uint8_t kApiOpenGl = 2;                        // SDL2 uses OpenGL ES
constexpr size_t kPageSize = 0x1000;

struct ResolutionCalls {
    uint16_t width;
    uint16_t height;
    uint16_t calls;
} __attribute__((packed));

struct FpsBlock {
    uint32_t magic;
    uint8_t fps;
    float fps_average;
    bool plugin_active;
    uint8_t fps_locked;
    uint8_t fps_mode;
    uint8_t zero_sync;
    uint8_t patch_applied;
    uint8_t api;
    uint32_t ticks[10];
    uint8_t buffers;
    uint8_t set_buffers;
    uint8_t active_buffers;
    uint8_t set_active_buffers;
    uint8_t display_sync;
    ResolutionCalls render[8];
    ResolutionCalls viewport[8];
    bool force_original_refresh_rate;
    bool dont_force_60_in_docked;
    bool force_suspend;
    uint8_t current_refresh_rate;
    float read_speed_per_second;
    uint8_t fps_locked_docked;
    uint64_t frame_number;
    int8_t expected_set_buffers;
} __attribute__((packed));

static_assert(sizeof(ResolutionCalls) == 6, "SaltyNX resolution calls are 6 bytes");
static_assert(sizeof(FpsBlock) == 174, "SaltyNX NX-FPS block is 174 bytes");

SharedMemory g_memory{};
bool g_mapped = false;
uint8_t *g_base = nullptr;
FpsBlock *g_block = nullptr;
int g_attempts = 0;
bool g_logged_failure = false;
bool g_logged_ready = false;

uint8_t g_fps = 0;
float g_fps_average = 0.0f;
uint16_t g_width = 0, g_height = 0;
uint64_t g_prev_tick = 0;
unsigned g_tick_pos = 0;
const void *g_last_block = nullptr;

uint64_t g_second_tick = 0;
uint64_t g_second_frames = 0;
uint64_t g_total_frames = 0;
double g_fps_history[10] = {};
int g_history_count = 0, g_history_pos = 0;
double g_fps_sum = 0.0;

uint32_t read_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

FpsBlock *find_block(void)
{
    if (!g_base) return nullptr;
    for (size_t off = 0; off + sizeof(uint32_t) <= kPageSize; off += 4) {
        if (read_u32(g_base + off) == kFpsMagic)
            return reinterpret_cast<FpsBlock *>(g_base + off);
    }
    return nullptr;
}

Result reserve_block(Service *s, uint64_t size, uint64_t *offset)
{
    return serviceDispatchInOut(s, 6, size, *offset, .in_send_pid = true);
}

Result get_page(Service *s, Handle *out)
{
    return serviceDispatch(s, 7, .in_send_pid = true, .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
                           .out_handles = out);
}

Result end_session(Service *s)
{
    const uint64_t zero = 0;
    return serviceDispatchIn(s, 0, zero, .in_send_pid = true);
}

void warn_num(const char *text, Result rc)
{
    fprintf(stderr, "[saltynx] %s 0x%X\n", text, (unsigned)rc);
}

/* The port has one session. A forwarder may allow only one port session in
 * total, and libnx already uses it for "sm:". Raise our limit if allowed, or
 * briefly release "sm:" on later attempts. */
bool make_room(bool allow_sm_release, bool *sm_released)
{
    *sm_released = false;
    u64 raw = 0;
    Handle limit = INVALID_HANDLE;
    if (R_SUCCEEDED(svcGetInfo(&raw, InfoType_ResourceLimit, INVALID_HANDLE, 0)))
        limit = static_cast<Handle>(raw);
    else if (R_SUCCEEDED(svcGetInfo(&raw, InfoType_ResourceLimit, CUR_PROCESS_HANDLE, 0)))
        limit = static_cast<Handle>(raw);
    if (limit == INVALID_HANDLE) return true;

    s64 used = 0, max = 0;
    bool ok = R_SUCCEEDED(svcGetResourceLimitCurrentValue(&used, limit, LimitableResource_Sessions)) &&
              R_SUCCEEDED(svcGetResourceLimitLimitValue(&max, limit, LimitableResource_Sessions));
    bool room = !ok || used < max;
    if (!room && envIsSyscallHinted(0x7E)) {             /* svcSetResourceLimitLimitValue */
        s64 current = 0;
        if (R_SUCCEEDED(svcGetResourceLimitLimitValue(&current, limit, LimitableResource_Sessions))) {
            if (R_SUCCEEDED(svcSetResourceLimitLimitValue(limit, LimitableResource_Sessions, static_cast<u64>(current + 4)))) {
                used = 0; max = 0;
                if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&used, limit, LimitableResource_Sessions)) &&
                    R_SUCCEEDED(svcGetResourceLimitLimitValue(&max, limit, LimitableResource_Sessions)))
                    room = used < max;
            }
        }
    }
    if (!room && allow_sm_release) {
        smExit();                                        /* libnx counts references */
        used = 0; max = 0;
        if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&used, limit, LimitableResource_Sessions)) &&
            R_SUCCEEDED(svcGetResourceLimitLimitValue(&max, limit, LimitableResource_Sessions)) && used < max) {
            *sm_released = true;
            room = true;
        } else {
            smInitialize();
        }
    }
    svcCloseHandle(limit);
    return room;
}

void start_heartbeat_ticks(FpsBlock *b)
{
    if (b->ticks[0] != 0) return;
    uint32_t per_frame = static_cast<uint32_t>(armGetSystemTickFreq() / 60);
    if (!per_frame) per_frame = 1;
    for (int i = 0; i < 10; i++) b->ticks[i] = per_frame;
}

void seed_block(FpsBlock *b)
{
    b->plugin_active = true;
    b->api = kApiOpenGl;
    b->fps = g_fps;
    b->fps_average = g_fps_average;
    b->frame_number = g_total_frames;
    if (g_width && g_height) {
        const uint16_t count = g_fps ? static_cast<uint16_t>(g_fps) : static_cast<uint16_t>(1);
        ResolutionCalls r = { g_width, g_height, count };
        b->render[0] = r;
        b->viewport[0] = r;
    }
    start_heartbeat_ticks(b);
}

void warn_ready(const FpsBlock *b)
{
    if (g_logged_ready) return;
    g_logged_ready = true;
    unsigned offset = g_base ? static_cast<unsigned>(reinterpret_cast<const uint8_t *>(b) - g_base) : 0;
    fprintf(stderr, "[saltynx] FPS block ready at page offset 0x%X\n", offset);
}

bool attach_existing(void)
{
    if (!g_mapped) return false;
    FpsBlock *b = find_block();
    if (!b) return false;
    g_block = b;
    seed_block(b);
    warn_ready(b);
    return true;
}

/* One connection attempt. Returns true when the shared page and the FPS block are ready. */
bool connect_once(bool allow_sm_release)
{
    bool sm_released = false;
    if (!make_room(allow_sm_release, &sm_released)) {
        ++g_attempts;
        if (!g_logged_failure) {
            g_logged_failure = true;
            fprintf(stderr, "[saltynx] no room for the SaltySD session\n");
        }
        return false;
    }

    bool ready = false;
    Result rc_port = 0;
    Handle port = INVALID_HANDLE;
    rc_port = svcConnectToNamedPort(&port, "SaltySD");
    if (R_SUCCEEDED(rc_port)) {
        Service s{};
        s.session = port;

        if (!g_mapped) {
            Handle mem = INVALID_HANDLE;
            Result rc = get_page(&s, &mem);
            if (R_SUCCEEDED(rc)) {
                shmemLoadRemote(&g_memory, mem, kPageSize, Perm_Rw);
                if (R_SUCCEEDED(shmemMap(&g_memory))) {
                    g_base = static_cast<uint8_t *>(shmemGetAddr(&g_memory));
                    g_mapped = true;
                } else {
                    svcCloseHandle(mem);
                }
            }
        }

        if (g_mapped) {
            FpsBlock *existing = find_block();
            if (existing) {
                g_block = existing;
                ready = true;
            } else {
                uint64_t offset = 0;
                if (R_SUCCEEDED(reserve_block(&s, sizeof(FpsBlock), &offset)) && offset + sizeof(FpsBlock) <= kPageSize) {
                    FpsBlock *b = reinterpret_cast<FpsBlock *>(g_base + offset);
                    memset(b, 0, sizeof *b);
                    b->magic = kFpsMagic;
                    g_block = b;
                    ready = true;
                }
            }
        }

        end_session(&s);
        svcCloseHandle(port);
    }

    if (sm_released) smInitialize();

    if (ready && g_block) {
        seed_block(g_block);
        warn_ready(g_block);
        g_attempts = 0;
        g_logged_failure = false;
        return true;
    }

    ++g_attempts;
    if (!g_logged_failure) {
        g_logged_failure = true;
        if (R_SUCCEEDED(rc_port)) fprintf(stderr, "[saltynx] SaltySD connected but no FPS block was available\n");
        else warn_num("[saltynx] SaltySD not connected (SaltyNX missing or busy), error", rc_port);
    }
    return false;
}

void publish(double fps_last_second, double fps_average, uint32_t width, uint32_t height)
{
    const double clamped = fps_last_second < 0.0 ? 0.0 : (fps_last_second > 255.0 ? 255.0 : fps_last_second);
    g_fps = static_cast<uint8_t>(clamped + 0.5);
    g_fps_average = static_cast<float>(fps_average);
    g_width = static_cast<uint16_t>(width);
    g_height = static_cast<uint16_t>(height);

    if (!g_block || g_block->magic != kFpsMagic) g_block = nullptr;
    if (!g_block) {
        if (g_mapped && attach_existing()) return;
        connect_once(g_attempts >= 3);
        if (!g_block) return;
    }
    seed_block(g_block);
}

void heartbeat(uint32_t width, uint32_t height)
{
    FpsBlock *b = g_block;
    if (!b || b->magic != kFpsMagic) {
        g_block = nullptr;
        return;
    }
    b->plugin_active = true;
    b->api = kApiOpenGl;
    if (g_last_block != b) {
        g_last_block = b;
        g_prev_tick = 0;
    }
    uint64_t now = armGetSystemTick();
    if (g_prev_tick != 0) {
        uint64_t delta = now - g_prev_tick;
        b->ticks[g_tick_pos] = static_cast<uint32_t>(delta > 0xFFFFFFFFull ? 0xFFFFFFFFull : delta);
        g_tick_pos = (g_tick_pos + 1) % 10;
    }
    g_prev_tick = now;
    b->frame_number = g_total_frames;
    if (width && height) {
        const uint16_t count = b->fps ? static_cast<uint16_t>(b->fps) : static_cast<uint16_t>(1);
        ResolutionCalls r = { static_cast<uint16_t>(width), static_cast<uint16_t>(height), count };
        b->render[0] = r;
        b->viewport[0] = r;
    }
}

}  // namespace

extern "C" void gunstars_saltynx_init(void)
{
    if (attach_existing()) return;
    connect_once(false);
}

extern "C" void gunstars_saltynx_frame(uint32_t width, uint32_t height)
{
    ++g_total_frames;
    heartbeat(width, height);

    uint64_t now = armGetSystemTick();
    const uint64_t freq = armGetSystemTickFreq();
    if (!freq) return;
    if (!g_second_tick) {
        g_second_tick = now;
        g_second_frames = 0;
    }
    uint64_t elapsed = now - g_second_tick;
    if (elapsed >= freq) {
        double fps = static_cast<double>(g_total_frames - g_second_frames) * static_cast<double>(freq) / static_cast<double>(elapsed);
        g_fps_sum -= g_fps_history[g_history_pos];
        g_fps_history[g_history_pos] = fps;
        g_fps_sum += fps;
        g_history_pos = (g_history_pos + 1) % 10;
        if (g_history_count < 10) ++g_history_count;
        double average = g_history_count ? g_fps_sum / g_history_count : fps;
        publish(fps, average, width, height);
        g_second_tick = now;
        g_second_frames = g_total_frames;
    }
}

#endif /* __SWITCH__ */
