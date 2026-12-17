#include "gfx/gsdump/gs_backend_trace.h"
#include "gfx/gs/gs_vram.h"
#include "gfx/gsdump/gs_frame_image.h"
#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include <algorithm>
#include <chrono>
#include <cfenv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>

using namespace dq8::gfx;

namespace {
void read(std::ifstream &file, void *bytes, size_t size) {
    if (!file.read(static_cast<char *>(bytes), size))
        throw std::runtime_error("Truncated trace");
}
template <class T> T decode(const std::vector<uint8_t> &data) {
    if (data.size() != sizeof(T)) throw std::runtime_error("Incompatible record size");
    T value{};
    std::memcpy(&value, data.data(), sizeof(T));
    return value;
}
} // namespace

int main(int argc, char **argv) try {
    if (const char *rounding = std::getenv("DQ8_GS_REPLAY_ROUNDING")) {
        if (std::strcmp(rounding, "zero") == 0) std::fesetround(FE_TOWARDZERO);
        else if (std::strcmp(rounding, "nearest") != 0) throw std::runtime_error("Unknown replay rounding mode");
    }
    if (argc != 4 || (std::string(argv[2]) != "sw" && std::string(argv[2]) != "sdlgpu")) {
        std::fprintf(stderr, "Usage: dq8-gs-trace-replay TRACE sw|sdlgpu OUTPUT_PREFIX\n");
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    std::array<uint32_t, 6> header{};
    read(file, header.data(), sizeof(header));
    if (header != kGsTraceHeader) throw std::runtime_error("Incompatible trace ABI");
    uint32_t size = 0;
    read(file, &size, sizeof(size));
    if (size != 4u * 1024u * 1024u) throw std::runtime_error("Invalid VRAM size");
    std::vector<uint8_t> vram(size);
    read(file, vram.data(), vram.size());
    std::string error;
    std::unique_ptr<GSRasterBackend> backend;
    SdlGpuBackend *gpu = nullptr;
    if (std::string(argv[2]) == "sw") backend = std::make_unique<GSCpuBackend>();
    else {
        auto hardware = createSdlGpuBackend(error);
        if (!hardware) throw std::runtime_error(error);
        gpu = hardware.get();
        if (const char *scaleEnv = std::getenv("DQ8_GFX_REPLAY_SCALE")) {
            const long s = std::atol(scaleEnv);
            if (s >= 1 && s <= 8)
                gpu->setResolutionScale(static_cast<uint32_t>(s));
        }
        backend = std::move(hardware);
    }
    const char *workerValue = std::getenv("DQ8_GS_WORKER");
    const bool worker = workerValue && std::strcmp(workerValue, "1") == 0;
    if (worker)
        backend = std::make_unique<GSThreadedBackend>(std::move(backend));
    backend->Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
    const bool traceDraws = std::getenv("DQ8_GS_TRACE_DRAWS") != nullptr;
    const bool traceTransfers = std::getenv("DQ8_GS_TRACE_TRANSFERS") != nullptr;
    if (traceDraws)
        std::setvbuf(stdout, nullptr, _IONBF, 0u);
    const char *probeValue = std::getenv("DQ8_GS_TRACE_PROBE_DRAW");
    const uint64_t probeDraw = probeValue ? std::stoull(probeValue) : std::numeric_limits<uint64_t>::max();
    uint64_t records = 0, draws = 0, frames = 0;
    double seconds = 0;
    while (file.peek() != std::char_traits<char>::eof()) {
        GsTraceOp op;
        read(file, &op, sizeof(op));
        read(file, &size, sizeof(size));
        if (size > 16u * 1024u * 1024u) throw std::runtime_error("Oversized record");
        std::vector<uint8_t> data(size);
        read(file, data.data(), data.size());
        ++records;
        if (traceTransfers)
            std::fprintf(stderr, "[replay] record=%llu frame=%llu op=%u bytes=%u\n",
                static_cast<unsigned long long>(records), static_cast<unsigned long long>(frames),
                static_cast<unsigned>(op), size);
        const auto start = std::chrono::steady_clock::now();
        switch (op) {
        case GsTraceOp::Submit: {
            const auto batch = decode<GSPrimitiveBatch>(data);
            if (batch.vertexCount > 3u) throw std::runtime_error("Invalid primitive");
            if (traceDraws) {
                const auto &s = batch.state;
                const auto &c = s.context;
                // Texture minification metrics for textured triangles only; -1 when not applicable.
                // area      = whole triangle, in native GS pixels.
                // clip_area = the part inside the context scissor (0 when fully outside). SCISSOR
                //             is in window pixels with inclusive ends, hence x1 + 1 and y1 + 1.
                // rho_max, rho_min = largest and smallest singular value of d(u,v)/d(x,y), in texels
                //             per native pixel: extremes over the corners of the clipped polygon.
                // mid_max, mid_min = the same pair at the centroid of the clipped polygon. Weight
                //             these two by clip_area when aggregating over draws.
                double nativeArea = -1.0, clipArea = -1.0;
                double rhoMax = -1.0, rhoMin = -1.0, midMax = -1.0, midMin = -1.0;
                const bool texturedTriangle = (s.prim.type == GS_PRIM_TRIANGLE || s.prim.type == GS_PRIM_TRISTRIP ||
                                               s.prim.type == GS_PRIM_TRIFAN) && s.prim.tme && batch.vertexCount == 3u;
                if (texturedTriangle) {
                    const double offX = c.xyoffset.ofx / 16.0, offY = c.xyoffset.ofy / 16.0;
                    double x[3], y[3];
                    for (int i = 0; i < 3; ++i) {
                        x[i] = batch.vertices[i].x - offX;
                        y[i] = batch.vertices[i].y - offY;
                    }
                    const double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
                    if (det != 0.0) {
                        nativeArea = std::fabs(det) / 2.0;

                        // Sutherland-Hodgman against the scissor rectangle, one side at a time.
                        std::vector<std::array<double, 2>> polygon = {{x[0], y[0]}, {x[1], y[1]}, {x[2], y[2]}};
                        const auto clipSide = [&polygon](int axis, double limit, double sign) {
                            std::vector<std::array<double, 2>> kept;
                            for (size_t i = 0; i < polygon.size(); ++i) {
                                const auto &from = polygon[i];
                                const auto &to = polygon[(i + 1) % polygon.size()];
                                const double fromSide = sign * (from[axis] - limit);
                                const double toSide = sign * (to[axis] - limit);
                                if (fromSide >= 0.0) kept.push_back(from);
                                if ((fromSide < 0.0) != (toSide < 0.0)) {
                                    const double k = fromSide / (fromSide - toSide);
                                    kept.push_back({from[0] + (to[0] - from[0]) * k,
                                                    from[1] + (to[1] - from[1]) * k});
                                }
                            }
                            polygon.swap(kept);
                        };
                        clipSide(0, c.scissor.x0, 1.0);
                        clipSide(0, c.scissor.x1 + 1.0, -1.0);
                        clipSide(1, c.scissor.y0, 1.0);
                        clipSide(1, c.scissor.y1 + 1.0, -1.0);

                        // Area and centroid of the clipped polygon, as a fan around its first corner.
                        double twiceArea = 0.0, sumX = 0.0, sumY = 0.0;
                        for (size_t i = 1; i + 1 < polygon.size(); ++i) {
                            const double ax = polygon[i][0] - polygon[0][0], ay = polygon[i][1] - polygon[0][1];
                            const double bx = polygon[i + 1][0] - polygon[0][0], by = polygon[i + 1][1] - polygon[0][1];
                            const double cross = ax * by - bx * ay;
                            twiceArea += cross;
                            sumX += cross * (ax + bx);
                            sumY += cross * (ay + by);
                        }
                        clipArea = std::fabs(twiceArea) / 2.0;

                        // u = U/Q and v = V/Q, with U, V and Q affine in screen space. FST is Q = 1.
                        double nu[3], nv[3], nq[3];
                        for (int i = 0; i < 3; ++i) {
                            const auto &v = batch.vertices[i];
                            nu[i] = s.prim.fst ? v.u / 16.0 : double(v.s) * s.textureWidth;
                            nv[i] = s.prim.fst ? v.v / 16.0 : double(v.t) * s.textureHeight;
                            nq[i] = s.prim.fst ? 1.0 : double(v.q);
                        }
                        const auto gradient = [&](const double *f) -> std::array<double, 2> {
                            return {((f[1] - f[0]) * (y[2] - y[0]) - (f[2] - f[0]) * (y[1] - y[0])) / det,
                                    ((f[2] - f[0]) * (x[1] - x[0]) - (f[1] - f[0]) * (x[2] - x[0])) / det};
                        };
                        const auto gu = gradient(nu), gv = gradient(nv), gq = gradient(nq);
                        const auto qAt = [&](double px, double py) {
                            return nq[0] + gq[0] * (px - x[0]) + gq[1] * (py - y[0]);
                        };
                        const auto singularValues = [&](double px, double py) -> std::array<double, 2> {
                            const double q = qAt(px, py);
                            const double tu = (nu[0] + gu[0] * (px - x[0]) + gu[1] * (py - y[0])) / q;
                            const double tv = (nv[0] + gv[0] * (px - x[0]) + gv[1] * (py - y[0])) / q;
                            const double dudx = (gu[0] - tu * gq[0]) / q, dudy = (gu[1] - tu * gq[1]) / q;
                            const double dvdx = (gv[0] - tv * gq[0]) / q, dvdy = (gv[1] - tv * gq[1]) / q;
                            const double hi = (std::hypot(dudx + dvdy, dvdx - dudy) +
                                               std::hypot(dudx - dvdy, dvdx + dudy)) / 2.0;
                            const double lo = hi > 0.0 ? std::fabs(dudx * dvdy - dudy * dvdx) / hi : 0.0;
                            return {hi, lo};
                        };

                        // Slivers below 1e-6 px are rounding residue of the clip. Q must keep one
                        // sign, away from zero (same threshold as the backends), over the polygon.
                        bool measurable = clipArea > 1e-6;
                        for (const auto &p : polygon) {
                            const double q = qAt(p[0], p[1]);
                            if (!(std::fabs(q) > 1e-8) || (q > 0.0) != (qAt(polygon[0][0], polygon[0][1]) > 0.0))
                                measurable = false;
                        }
                        if (measurable) {
                            rhoMax = 0.0;
                            rhoMin = std::numeric_limits<double>::max();
                            for (const auto &p : polygon) {
                                const auto sv = singularValues(p[0], p[1]);
                                rhoMax = std::max(rhoMax, sv[0]);
                                rhoMin = std::min(rhoMin, sv[1]);
                            }
                            const auto mid = singularValues(polygon[0][0] + sumX / (3.0 * twiceArea),
                                                            polygon[0][1] + sumY / (3.0 * twiceArea));
                            midMax = mid[0];
                            midMin = mid[1];
                        }
                    }
                }
                std::printf("draw=%llu frame=%llu type=%u dst=%x/%u/%u mask=%08x src=%x/%u/%u %ux%u tme=%u abe=%u alpha=%llx test=%llx linear=%u clamp=%llx zbuf=%x/%u/%u tex1=%llx miptbp1=%llx miptbp2=%llx fst=%u area=%.3f clip_area=%.3f rho_max=%.3f rho_min=%.3f mid_max=%.3f mid_min=%.3f\n",
                    static_cast<unsigned long long>(draws), static_cast<unsigned long long>(frames),
                    s.prim.type, c.frame.fbp * 32u, c.frame.fbw, c.frame.psm, c.frame.fbmsk,
                    c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, s.textureWidth, s.textureHeight,
                    s.prim.tme, s.prim.abe, static_cast<unsigned long long>(c.alpha),
                    static_cast<unsigned long long>(c.test), s.linearFilter,
                    static_cast<unsigned long long>(c.clamp), c.zbuf.zbp * 32u,
                    c.zbuf.psm, c.zbuf.zmask, static_cast<unsigned long long>(c.tex1),
                    static_cast<unsigned long long>(c.miptbp1), static_cast<unsigned long long>(c.miptbp2),
                    static_cast<unsigned>(s.prim.fst), nativeArea, clipArea, rhoMax, rhoMin, midMax, midMin);
                for (unsigned i = 0; i < batch.vertexCount; ++i) {
                    const auto &v = batch.vertices[i];
                    std::printf("  xy=%.4f,%.4f z=%.0f uv=%u,%u stq=%.5g,%.5g,%.5g rgba=%u,%u,%u,%u\n",
                        v.x - c.xyoffset.ofx / 16.0f, v.y - c.xyoffset.ofy / 16.0f,
                        double(v.z), v.u, v.v, v.s, v.t, v.q, v.r, v.g, v.b, v.a);
                }
            }
            backend->Submit(batch);
            if (draws == probeDraw) {
                std::vector<uint8_t> snapshot;
                backend->SnapshotVram(snapshot);
                GsVram pixels;
                pixels.attach(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
                const auto &context = batch.state.context;
                FrameImage color, alpha;
                color.resize(context.scissor.x1 + 1u, context.scissor.y1 + 1u);
                alpha.resize(color.width, color.height);
                for (uint32_t y = 0u; y < color.height; ++y) {
                    for (uint32_t x = 0u; x < color.width; ++x) {
                        uint32_t rgba = pixels.read(context.frame.psm, context.frame.fbp << 5u,
                                                    context.frame.fbw, x, y);
                        if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S) {
                            const uint32_t r = rgba & 31u, g = (rgba >> 5u) & 31u, b = (rgba >> 10u) & 31u;
                            rgba = ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) |
                                   (((b << 3u) | (b >> 2u)) << 16u) | ((rgba & 0x8000u) << 16u);
                        }
                        const size_t offset = (static_cast<size_t>(y) * color.width + x) * 4u;
                        std::memcpy(color.rgba.data() + offset, &rgba, 4u);
                        color.rgba[offset + 3u] = 255u;
                        std::memset(alpha.rgba.data() + offset, static_cast<uint8_t>(rgba >> 24u), 3u);
                        alpha.rgba[offset + 3u] = 255u;
                    }
                }
                if (!writePng(std::string(argv[3]) + "-probe-color.png", color, error) ||
                    !writePng(std::string(argv[3]) + "-probe-alpha.png", alpha, error))
                    throw std::runtime_error(error);
                std::printf("Probed draw=%llu target=%x/%u/%u\n", static_cast<unsigned long long>(draws),
                            context.frame.fbp << 5u, context.frame.fbw, context.frame.psm);
                return 0;
            }
            ++draws; break;
        }
        case GsTraceOp::Transfer: {
            const auto command = decode<GSTransferCommand>(data);
            if (traceTransfers)
                std::fprintf(stderr, "[transfer] record=%llu frame=%llu dir=%u src=%x/%u/%u@%u,%u dst=%x/%u/%u@%u,%u size=%ux%u order=%u\n",
                    static_cast<unsigned long long>(records), static_cast<unsigned long long>(frames), command.direction,
                    command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm,
                    command.trxpos.ssax, command.trxpos.ssay,
                    command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                    command.trxpos.dsax, command.trxpos.dsay,
                    command.trxreg.rrw, command.trxreg.rrh, command.trxpos.dir);
            backend->BeginTransfer(command);
            break;
        }
        case GsTraceOp::Upload: backend->UploadImage(data.data(), size); break;
        case GsTraceOp::Flush: backend->Flush(); break;
        case GsTraceOp::TextureFlush: backend->TextureFlush(); break;
        case GsTraceOp::Reset: backend->Reset(); break;
        case GsTraceOp::Sync: backend->Sync(decode<GSSyncReason>(data)); break;
        case GsTraceOp::Clear: {
            uint32_t rgba;
            read(file, &rgba, sizeof(rgba));
            backend->ClearFramebuffer(decode<GSContext>(data), rgba); break;
        }
        case GsTraceOp::Write: {
            const auto a = decode<std::array<uint32_t, 6>>(data);
            backend->WriteVram(a[0], a[1], a[2], a[3], a[4], a[5]); break;
        }
        case GsTraceOp::Read: {
            const auto a = decode<std::array<uint32_t, 5>>(data);
            backend->ReadVram(a[0], a[1], a[2], a[3], a[4]); break;
        }
        case GsTraceOp::Consume: {
            const auto count = decode<uint32_t>(data);
            if (count > vram.size()) throw std::runtime_error("Oversized readback");
            std::vector<uint8_t> destination(count);
            backend->ConsumeLocalToHostBytes(destination.data(), count); break;
        }
        case GsTraceOp::Present: {
            const auto frame = backend->Present(decode<GSPresentationRequest>(data));
            seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (!frame.HasHostPixels()) throw std::runtime_error("No host frame");
            FrameImage image;
            image.resize(frame.width, frame.height);
            const uint32_t pitch = frame.rowPitchBytes ? frame.rowPitchBytes : frame.width * 4u;
            for (uint32_t y = 0; y < frame.height; ++y)
                std::memcpy(image.rgba.data() + y * frame.width * 4u, frame.pixels.data() + y * pitch, frame.width * 4u);
            const std::string path = std::string(argv[3]) + "-" + std::to_string(++frames);
            if (!writePng(path + ".png", image, error) || !writeRaw32(path + ".raw32", image, error))
                throw std::runtime_error(error);
            continue;
        }
        default: throw std::runtime_error("Unknown trace record");
        }
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }
    if (worker) {
        const auto start = std::chrono::steady_clock::now();
        backend->Sync(GSSyncReason::Finish);
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::printf("execution=worker (backend-seconds measures caller time, not worker CPU time)\n");
    }
    if (gpu && !gpu->lastError().empty()) throw std::runtime_error(gpu->lastError());
    std::printf("records=%llu draws=%llu frames=%llu backend-seconds=%.3f\n",
        static_cast<unsigned long long>(records), static_cast<unsigned long long>(draws),
        static_cast<unsigned long long>(frames), seconds);
    // Everything the backend holds, brought back to local memory. Two changes
    // to the backend that should not alter results can be compared by this
    // even where the presented frames never show the difference.
    std::vector<uint8_t> final;
    backend->SnapshotVram(final);
    uint64_t hash = 14695981039346656037ull;
    for (const uint8_t byte : final)
        hash = (hash ^ byte) * 1099511628211ull;
    std::printf("vram-hash=%016llx\n", static_cast<unsigned long long>(hash));
    if (gpu) {
        const auto s = gpu->stats();
        std::printf("resolves=%llu resolved-pixels=%llu refreshes=%llu draws=%llu passes=%llu feedback-copies=%llu gpu-local-copies=%llu\n",
            static_cast<unsigned long long>(s.colorResolves), static_cast<unsigned long long>(s.resolvedPixels),
            static_cast<unsigned long long>(s.colorRefreshes), static_cast<unsigned long long>(s.drawCalls),
            static_cast<unsigned long long>(s.renderPasses),
            static_cast<unsigned long long>(s.feedbackCopies),
            static_cast<unsigned long long>(s.gpuLocalCopies));
        std::printf("presents: native=%llu cpu-composed=%llu gpu-composed=%llu\n",
            static_cast<unsigned long long>(s.nativePresents),
            static_cast<unsigned long long>(s.composedPresents),
            static_cast<unsigned long long>(s.gpuComposedPresents));
        std::printf("approximations: blends=%llu saturated=%llu destination-alpha-factor=%llu "
                    "bit-masks=%llu destination-alpha-test=%llu alpha-fail=%llu "
                    "color-wrap=%llu untranslated-textures=%llu widened-alpha-replays=%llu "
                    "interrupted-covered-transfers=%llu\n",
            static_cast<unsigned long long>(s.inexactBlends),
            static_cast<unsigned long long>(s.saturatedBlendFactors),
            static_cast<unsigned long long>(s.destinationAlphaFactors),
            static_cast<unsigned long long>(s.partialChannelMasks),
            static_cast<unsigned long long>(s.destinationAlphaTests),
            static_cast<unsigned long long>(s.alphaFailModes),
            static_cast<unsigned long long>(s.disabledColorClamps),
            static_cast<unsigned long long>(s.untranslatedTextures),
            static_cast<unsigned long long>(s.widenedAlphaReplays),
            static_cast<unsigned long long>(s.interruptedCoveredTransfers));
    }
} catch (const std::exception &e) {
    std::fprintf(stderr, "%s\n", e.what()); return 1;
}
