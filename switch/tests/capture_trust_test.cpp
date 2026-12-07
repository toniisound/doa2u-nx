// SPDX-License-Identifier: GPL-3.0-or-later
// The Switch's additions to D3dCapturePacket (0.7.1's resident textures have
// upstream's own tests): textures passed as guest pointers, and static guest
// geometry passed the same way once it repeats.
#include "d3d_presenter_capture.h"

#include <cstdio>
#include <cstring>

namespace {

bool check(bool condition, const char *what)
{
    if (!condition) std::fprintf(stderr, "FAIL %s\n", what);
    return condition;
}

RecompD3dPresenterCommand draw(const unsigned char *vertices, const unsigned char *texture)
{
    RecompD3dPresenterCommand command{};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    command.data.draw.vertex_bytes = vertices;
    command.data.draw.vertex_count = 4u;
    command.data.draw.vertex_stride = 16u;
    command.data.draw.texture_bytes = texture;
    command.data.draw.texture_byte_count = 256u;
    return command;
}

const unsigned char *texture(const D3dCapturePacket &packet, size_t i)
{
    return static_cast<const unsigned char *>(packet.command(i).data.draw.texture_bytes);
}

const unsigned char *vertices(const D3dCapturePacket &packet, size_t i)
{
    return static_cast<const unsigned char *>(packet.command(i).data.draw.vertex_bytes);
}

bool runDirect()
{
    D3dCapturePacket::setDirectTextures(true);
    unsigned char vb[64], tex[256];
    std::memset(vb, 1, sizeof vb);
    std::memset(tex, 2, sizeof tex);
    D3dCapturePacket packet;
    bool ok = check(packet.add(draw(vb, tex)) == RECOMP_D3D_PRESENTER_OK, "direct add");
    packet.seal();
    ok &= check(texture(packet, 0u) == tex, "direct texture points at the source");
    ok &= check(vertices(packet, 0u) != vb && vertices(packet, 0u)[0] == 1, "vertices are still copied");
    const D3dCaptureStats stats = d3d_capture_take_stats();
    ok &= check(stats.direct_bytes == sizeof tex && stats.copied_bytes == sizeof vb, "direct stats");
    D3dCapturePacket::setDirectTextures(false);
    return ok;
}

// Guest geometry with the same sampled bytes in enough frames goes direct;
// a change starts the count again, and memory outside the guest range is
// always copied.
bool runStable()
{
    static unsigned char guest[4096];
    unsigned char scratch[64];
    std::memset(guest, 1, sizeof guest);
    std::memset(scratch, 1, sizeof scratch);
    D3dCapturePacket::setStableGeometry(guest, sizeof guest, 3u);
    const auto frame = [&](const unsigned char *vertices) {
        D3dCapturePacket packet;
        packet.add(draw(vertices, nullptr));
        packet.add(draw(vertices, nullptr));  // twice in a frame counts once
        packet.seal();
        const auto *out = static_cast<const unsigned char *>(packet.command(0u).data.draw.vertex_bytes);
        D3dCapturePacket::noteFrame();
        return out;
    };
    bool ok = true;
    for (int f = 0; f < 3; ++f) ok &= check(frame(guest) != guest, "copied while the count builds");
    ok &= check(frame(guest) == guest, "direct after three repeated frames");
    guest[0] = 2u;  // sampled byte: the span changed
    ok &= check(frame(guest) != guest, "copied again after a change");
    for (int f = 0; f < 6; ++f) ok &= check(frame(scratch) != scratch, "scratch memory always copied");
    ok &= check(d3d_capture_take_stats().stable_bytes == 2u * 64u, "stable stats");
    D3dCapturePacket::setStableGeometry(nullptr, 0u, 0u);
    return ok;
}

} // namespace

int main()
{
    const bool ok = runDirect() && runStable();
    std::printf(ok ? "PASS capture direct\n" : "FAIL capture direct\n");
    return ok ? 0 : 1;
}
