#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {
std::vector<uint8_t> read(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

uint64_t hash(const void *bytes, size_t size, uint64_t value = 14695981039346656037ull) {
    const auto *data = static_cast<const uint8_t *>(bytes);
    for (size_t i = 0; i < size; ++i)
        value = (value ^ data[i]) * 1099511628211ull;
    return value;
}

struct Context {
    PS2Memory memory;
    GS gs;
    VU1Interpreter vu;
    uint8_t *code = nullptr;
    uint8_t *data = nullptr;
    std::vector<uint8_t> uncachedCode;
    std::vector<std::vector<uint8_t>> packets;
    bool patchOnPacket = false;
    bool patchedDuringPacket = false;
    uint32_t patchedPC = 0u;
    uint64_t patchedOriginal = 0u;
    bool isVu0;
    explicit Context(bool vu0) : vu(vu0 ? VU1Interpreter::Unit::VU0 : VU1Interpreter::Unit::VU1), isVu0(vu0) {}
    void writeCode(uint32_t pc, uint64_t instruction) {
        memory.write64((isVu0 ? PS2_VU0_CODE_BASE : PS2_VU1_CODE_BASE) + pc, instruction);
        if (!uncachedCode.empty())
            std::memcpy(code + pc, &instruction, sizeof(instruction));
    }
    bool load(const std::vector<uint8_t> &microcode, bool oracle) {
        if (!memory.initialize()) return false;
        gs.init(memory.getGSVRAM(), PS2_GS_VRAM_SIZE, &memory.gs());
        code = isVu0 ? memory.getVU0Code() : memory.getVU1Code();
        data = isVu0 ? memory.getVU0Data() : memory.getVU1Data();
        std::memcpy(code, microcode.data(), microcode.size());
        if (isVu0) memory.markVU0CodeModified();
        else memory.markVU1CodeModified();
        // The oracle decodes raw bytes, independently of either execution cache.
        if (oracle) {
            uncachedCode = microcode;
            code = uncachedCode.data();
        }
        vu.setCompiledExecutionEnabled(!oracle);
        memory.setGifPacketCallback([this](const uint8_t *packet, uint32_t size) {
            packets.emplace_back(packet, packet + size);
            if (patchOnPacket) {
                patchOnPacket = false;
                patchedDuringPacket = true;
                patchedPC = vu.state().pc;
                std::memcpy(&patchedOriginal, code + patchedPC, sizeof(uint64_t));
                writeCode(patchedPC, 0x400002ff10060007ull);
            }
        });
        return true;
    }
    void start(const VU1State &initial, const std::vector<uint8_t> &input) {
        vu.reset();
        vu.state() = initial;
        std::memcpy(data, input.data(), input.size());
        packets.clear();
        entered = false;
    }
    void run(const VU1State &initial, uint32_t cycles) {
        const uint32_t codeSize = isVu0 ? PS2_VU0_CODE_SIZE : PS2_VU1_CODE_SIZE;
        const uint32_t dataSize = isVu0 ? PS2_VU0_DATA_SIZE : PS2_VU1_DATA_SIZE;
        // Only execute() takes the clip flags over from a state just set.
        if (entered)
            vu.resume(code, codeSize, data, dataSize, gs, &memory, initial.top, initial.itop, cycles);
        else
            vu.execute(code, codeSize, data, dataSize, gs, &memory, initial.pc, initial.top, initial.itop, cycles);
        entered = true;
    }

private:
    bool entered = false;
};

bool sameState(const Context &reference, const Context &compiled) {
    VU1State state;
    std::memcpy(&state, &compiled.vu.state(), sizeof(state));
    // Scheduled code can leave sticky FMAC bits of VU1 unset that no program reads.
    if (!compiled.isVu0 && compiled.vu.scheduledPairsExecuted() != 0u)
        state.status |= reference.vu.state().status & 0x3C0u;
    return std::memcmp(&reference.vu.state(), &state, sizeof(state)) == 0;
}

// Bit patterns that arithmetic or address code treats specially, among random ones.
uint32_t oddWord(std::mt19937 &random) {
    static constexpr uint32_t kOdd[] = {
        0u, 0x80000000u, 1u, 0x80000001u, 0x007FFFFFu, 0x00800000u, 0x80800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
        0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFFFFFFFu, 0x3F800000u, 0xBF800000u, 0x7F000000u, 0x4F000000u};
    const uint32_t bits = random();
    switch (bits & 3u) {
    case 0u: return kOdd[(bits >> 2u) % std::size(kOdd)];
    case 1u: return (bits & 0x807FFFF0u) | ((0x70u + ((bits >> 2u) & 0x1Fu)) << 23u); // near one
    case 2u: return (bits >> 4u) & 0x3FFu;
    default: return static_cast<uint32_t>(random());
    }
}

// Run a capture over and over with altered input, stopping it at random points.
bool fuzz(const std::vector<uint8_t> &code, const std::vector<uint8_t> &data, const VU1State &captured,
          bool vu0, unsigned long rounds) {
    auto reference = std::make_unique<Context>(vu0), compiled = std::make_unique<Context>(vu0);
    if (!reference->load(code, true) || !compiled->load(code, false)) return false;
    uint64_t slices = 0u, cycles = 0u, broken = 0u;
    for (unsigned long round = 0u; round < rounds; ++round) {
        std::mt19937 random(static_cast<uint32_t>(round * 2654435761u + captured.pc));
        VU1State initial = captured;
        std::vector<uint8_t> input = data;
        // From the capture as it is to nothing but noise.
        const uint32_t amount = std::array<uint32_t, 4>{0u, 4u, 128u, 4096u}[round & 3u];
        for (uint32_t i = 0u; i < amount; ++i) {
            const uint32_t word = oddWord(random);
            std::memcpy(input.data() + (random() % input.size() & ~3u), &word, sizeof(word));
        }
        if (amount != 0u) {
            for (uint32_t i = 0u; i < 8u; ++i)
                initial.vf[1u + random() % 31u][random() % 4u] = std::bit_cast<float>(oddWord(random));
            if (random() % 2u)
                initial.vi[1u + random() % 15u] = static_cast<int16_t>(oddWord(random));
            if (random() % 4u == 0u)
                initial.top = random() & 0x3FFu;
            // Only arithmetic writes ACC, so it never holds a denormal, infinity or NaN.
            const uint32_t sum = oddWord(random);
            initial.acc[random() % 4u] = std::isnormal(std::bit_cast<float>(sum)) ? std::bit_cast<float>(sum) : 0.0f;
            initial.clip = random() & 0xFFFFFFu;
            initial.status = captured.status | (random() & 0xC3Fu);
        }
        for (auto *ctx : {reference.get(), compiled.get()})
            ctx->start(initial, input);
        const bool wide = (round >> 2u) % 4u == 0u;
        for (uint32_t slice = 0u; slice < 4u; ++slice) {
            const uint32_t budget = wide ? 65536u : 4096u + random() % 8192u;
            const uint64_t before = reference->vu.state().cycles;
            for (auto *ctx : {reference.get(), compiled.get()})
                ctx->run(initial, budget);
            const VU1State &expected = reference->vu.state(), &actual = compiled->vu.state();
            // The interpreter gives up when PATH1 meets a malformed GIF tag, wherever it
            // is by then. Without an E bit two pairs back, that is what stopped it.
            uint32_t endBit = 0u;
            std::memcpy(&endBit, code.data() + ((expected.pc - 12u) & (code.size() - 1u)), sizeof(endBit));
            if (expected.cycles - before < budget && (endBit & 0x40000000u) == 0u) {
                ++broken;
                break;
            }
            const bool stateOk = sameState(*reference, *compiled);
            const bool dataOk = std::memcmp(reference->data, compiled->data, data.size()) == 0;
            if (!stateOk || !dataOk || reference->packets != compiled->packets) {
                std::fprintf(stderr, "Fuzz mismatch: round=%lu slice=%u budget=%u cycles %llu -> %llu/%llu pc %x/%x "
                             "state %s data %s packets %s\n", round, slice, budget,
                             static_cast<unsigned long long>(before), static_cast<unsigned long long>(expected.cycles),
                             static_cast<unsigned long long>(actual.cycles), expected.pc, actual.pc,
                             stateOk ? "ok" : "DIFF", dataOk ? "ok" : "DIFF",
                             reference->packets == compiled->packets ? "ok" : "DIFF");
                const auto *want = reinterpret_cast<const uint32_t *>(&expected);
                const auto *got = reinterpret_cast<const uint32_t *>(&actual);
                for (size_t i = 0u; i < sizeof(VU1State) / 4u; ++i)
                    if (want[i] != got[i])
                        std::fprintf(stderr, "  state word %zu: %08x, got %08x\n", i, want[i], got[i]);
                return false;
            }
            ++slices;
            cycles += expected.cycles - before;
            // Short of its budget the program has ended, or stopped for good.
            if (expected.cycles - before < budget) break;
        }
    }
    std::printf("Fuzzed %lu rounds, %llu broken, %llu slices, %llu cycles; scheduled pairs=%llu of %llu\n", rounds,
                static_cast<unsigned long long>(broken), static_cast<unsigned long long>(slices),
                static_cast<unsigned long long>(cycles),
                static_cast<unsigned long long>(compiled->vu.scheduledPairsExecuted()),
                static_cast<unsigned long long>(compiled->vu.compiledPairsExecuted() +
                                                compiled->vu.interpretedPairsExecuted()));
    return true;
}

bool verifyBoundaries(const std::vector<uint8_t> &code, const std::vector<uint8_t> &data,
                      const VU1State &initial, bool vu0, const char *profilePath = nullptr) {
    std::set<std::array<uint64_t, 4>> blocks;
    auto referenceContext = std::make_unique<Context>(vu0);
    auto compiledContext = std::make_unique<Context>(vu0);
    auto &reference = *referenceContext;
    auto &compiled = *compiledContext;
    if (!reference.load(code, true) || !compiled.load(code, false)) return false;
    const auto reset = [&](Context &ctx) { ctx.start(initial, data); };
    const auto run = [&](Context &ctx, uint32_t cycles) { ctx.run(initial, cycles); };
    const auto equal = [&] {
        return sameState(reference, compiled) &&
               std::memcmp(reference.data, compiled.data, data.size()) == 0 &&
               reference.packets == compiled.packets;
    };
    reset(reference);
    run(reference, 65536u);
    // Whole compiled programs only start with a wide budget; the sliced runs
    // below never give them one.
    reset(compiled);
    run(compiled, 65536u);
    if (!equal()) {
        std::fprintf(stderr, "Wide-budget execution differs\n");
        return false;
    }
    const uint64_t endCycle = reference.vu.state().cycles;
    const VU1State finalState = reference.vu.state();
    const std::vector<uint8_t> finalData(reference.data, reference.data + data.size());
    const auto finalPackets = reference.packets;
    uint64_t boundaries = 0;
    for (uint32_t budget : {1u, 2u, 3u, 7u, 31u, 127u, 65536u}) {
        reset(reference);
        reset(compiled);
        uint32_t blockRemaining = 0u;
        for (uint64_t previous = 0; previous < endCycle;) {
            const uint32_t pc = reference.vu.state().pc;
            if (profilePath && budget == 1u && blockRemaining == 0u && pc + 32ull <= code.size()) {
                std::array<uint64_t, 4> words;
                std::memcpy(words.data(), code.data() + pc, sizeof(words));
                blocks.insert(words);
                blockRemaining = 4u;
            }
            const uint32_t slice = static_cast<uint32_t>(std::min<uint64_t>(budget, endCycle - previous));
            run(reference, slice);
            run(compiled, slice);
            if (blockRemaining && reference.vu.state().pc != pc) {
                --blockRemaining;
                if (reference.vu.state().pc != pc + 8u)
                    blockRemaining = 0u;
            }
            if (!equal()) {
                std::fprintf(stderr, "Differential mismatch: budget=%u boundary=%llu ref PC=%x native PC=%x\n",
                             budget, static_cast<unsigned long long>(previous),
                             reference.vu.state().pc, compiled.vu.state().pc);
                return false;
            }
            ++boundaries;
            const auto current = reference.vu.state().cycles;
            if (current <= previous) return false;
            previous = current;
        }
        if (std::memcmp(&reference.vu.state(), &finalState, sizeof(VU1State)) != 0 ||
            std::memcmp(reference.data, finalData.data(), data.size()) != 0 ||
            reference.packets != finalPackets) {
            std::fprintf(stderr, "Resumed execution differs from uninterrupted execution: budget=%u\n", budget);
            return false;
        }
    }
    // Editing any pair must invalidate every overlapping native block.
    for (uint32_t offset : {0u, 8u, 16u, 24u}) {
        const uint32_t patchPC = (initial.pc + offset) % static_cast<uint32_t>(code.size());
        uint64_t original;
        std::memcpy(&original, code.data() + patchPC, sizeof(original));
        for (auto *ctx : {&reference, &compiled}) reset(*ctx);
        for (uint32_t slice = 0; slice < 64u; ++slice) {
            if (slice == 1u || slice == 16u) {
                const uint64_t instruction = slice == 1u ? 0x000002ff10060007ull : original;
                for (auto *ctx : {&reference, &compiled})
                    ctx->writeCode(patchPC, instruction);
            }
            run(reference, 1u);
            run(compiled, 1u);
            if (!equal()) {
                std::fprintf(stderr, "Microcode invalidation mismatch: offset=%u slice=%u\n", offset, slice);
                return false;
            }
            ++boundaries;
        }
        // Enter at the block head with a wide budget after changing a later pair.
        for (uint64_t instruction : std::array<uint64_t, 2>{0x000002ff10060007ull, original}) {
            for (auto *ctx : {&reference, &compiled}) {
                ctx->writeCode(patchPC, instruction);
                reset(*ctx);
                run(*ctx, 127u);
            }
            if (!equal()) {
                std::fprintf(stderr, "Overlapping block invalidation mismatch: offset=%u\n", offset);
                return false;
            }
            ++boundaries;
        }
    }
    if (!finalPackets.empty()) {
        // Scheduled programs send a packet too late for a callback to change what follows it.
        compiled.vu.setScheduledExecutionEnabled(false);
        for (auto *ctx : {&reference, &compiled}) {
            reset(*ctx);
            ctx->patchOnPacket = true;
            run(*ctx, 65536u);
        }
        if (!equal() || !reference.patchedDuringPacket || !compiled.patchedDuringPacket) {
            std::fprintf(stderr, "Code modification during a GIF callback differs\n");
            return false;
        }
        for (auto *ctx : {&reference, &compiled})
            ctx->writeCode(ctx->patchedPC, ctx->patchedOriginal);
        ++boundaries;
    }
    std::printf("Verified %llu resumed boundaries; native pairs=%llu fallback pairs=%llu\n",
                static_cast<unsigned long long>(boundaries),
                static_cast<unsigned long long>(compiled.vu.compiledPairsExecuted()),
                static_cast<unsigned long long>(compiled.vu.interpretedPairsExecuted()));
    if (profilePath) {
        std::ofstream output(profilePath);
        output << "VU-BLOCKS 1\n";
        for (const auto &block : blocks) {
            output << (vu0 ? 0 : 1);
            for (uint64_t word : block)
                output << ' ' << std::hex << std::setfill('0') << std::setw(16) << word;
            output << '\n';
        }
        if (!output) return false;
        std::printf("Recorded %zu executed block entries in %s\n", blocks.size(), profilePath);
    }
    return true;
}
} // namespace

// Captures are local .code/.data/.state files; state uses this build's VU1State ABI.
int main(int argc, char **argv) {
    const char *profilePath = argc == 4 && std::strncmp(argv[3], "--emit-aot=", 11u) == 0 ? argv[3] + 11u : nullptr;
    const bool fuzzing = argc == 4 && std::strcmp(argv[3], "--fuzz") == 0;
    if (argc < 2 || argc > 4 || (argc == 4 && !profilePath && !fuzzing && std::strcmp(argv[3], "--verify") != 0) ||
        (profilePath && !*profilePath)) {
        std::fprintf(stderr, "Usage: dq8-vu-replay CAPTURE_PREFIX [REPETITIONS [--verify|--fuzz|--emit-aot=PATH]]\n");
        return 2;
    }
    char *end = nullptr;
    const unsigned long repetitions = argc >= 3 ? std::strtoul(argv[2], &end, 10) : 1000u;
    if (repetitions == 0 || repetitions > 1000000u || (end && *end))
        return 2;
    const std::string base = argv[1];
    const auto code = read(base + ".code");
    const auto data = read(base + ".data");
    const auto state = read(base + ".state");
    const bool vu0 = code.size() == PS2_VU0_CODE_SIZE;
    if ((!vu0 && code.size() != PS2_VU1_CODE_SIZE) ||
        data.size() != (vu0 ? PS2_VU0_DATA_SIZE : PS2_VU1_DATA_SIZE) ||
        state.size() != sizeof(VU1State)) {
        std::fprintf(stderr, "Missing capture or incompatible sizes: code=%zu data=%zu state=%zu\n",
                     code.size(), data.size(), state.size());
        return 2;
    }
    VU1State initial{};
    std::memcpy(&initial, state.data(), sizeof(initial));
    if (initial.pc + 8ull > code.size())
        return 2;
    if (fuzzing)
        return fuzz(code, data, initial, vu0, repetitions) ? 0 : 1;
    PS2Memory memory;
    if (!memory.initialize())
        return 2;
    GS gs;
    gs.init(memory.getGSVRAM(), PS2_GS_VRAM_SIZE, &memory.gs());
    VU1Interpreter vu(vu0 ? VU1Interpreter::Unit::VU0 : VU1Interpreter::Unit::VU1);
    uint8_t *vuCode = vu0 ? memory.getVU0Code() : memory.getVU1Code();
    uint8_t *vuData = vu0 ? memory.getVU0Data() : memory.getVU1Data();
    std::memcpy(vuCode, code.data(), code.size());
    if (vu0) memory.markVU0CodeModified();
    else memory.markVU1CodeModified();

    // Packets are set aside and hashed after the clock has stopped.
    uint64_t packets = 0;
    std::vector<uint8_t> sent;
    memory.setGifPacketCallback([&](const uint8_t *packet, uint32_t size) {
        ++packets;
        sent.insert(sent.end(), packet, packet + size);
    });
    uint64_t expected = 0;
    double elapsed = 0;
    const bool reuploadCode = std::getenv("PS2_VU_REPLAY_CODE_UPLOAD") != nullptr;
    for (unsigned long i = 0; i <= repetitions; ++i) {
        vu.reset();
        vu.state() = initial;
        std::memcpy(vuData, data.data(), data.size());
        packets = 0;
        sent.clear();
        if (reuploadCode) {
            std::memcpy(vuCode, code.data(), code.size());
            if (vu0) memory.markVU0CodeModified();
            else memory.markVU1CodeModified();
        }
        const auto start = std::chrono::steady_clock::now();
        vu.resume(vuCode, static_cast<uint32_t>(code.size()), vuData,
                  static_cast<uint32_t>(data.size()), gs, &memory, initial.top, initial.itop);
        const auto finish = std::chrono::steady_clock::now();
        uint64_t result = hash(&vu.state(), sizeof(VU1State));
        result = hash(vuData, data.size(), result);
        result = hash(sent.data(), sent.size(), result);
        result = hash(&packets, sizeof(packets), result);
        if (i == 0) expected = result;
        else if (result != expected) {
            std::fprintf(stderr, "Non-deterministic replay at iteration %lu\n", i);
            return 1;
        } else elapsed += std::chrono::duration<double>(finish - start).count();
    }
    std::printf("VU%u start=%x end=%x cycles=%llu packets=%llu bytes=%llu hash=%016llx us/run=%.3f n=%lu\n",
                vu0 ? 0u : 1u, initial.pc, vu.state().pc,
                static_cast<unsigned long long>(vu.state().cycles),
                static_cast<unsigned long long>(packets), static_cast<unsigned long long>(sent.size()),
                static_cast<unsigned long long>(expected), elapsed * 1e6 / repetitions, repetitions);
    std::printf("Execution: native pairs=%llu fallback pairs=%llu scheduled pairs=%llu\n",
                static_cast<unsigned long long>(vu.compiledPairsExecuted()),
                static_cast<unsigned long long>(vu.interpretedPairsExecuted()),
                static_cast<unsigned long long>(vu.scheduledPairsExecuted()));
    if (argc == 4 && !verifyBoundaries(code, data, initial, vu0, profilePath))
        return 1;
}
