#include "iop_emulator.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cctype>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <utility>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr int kSpu2DmaIrq[2] = {0x24, 0x28}; // IOP DMA channels 4 and 7

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        std::string toHex(uint32_t value)
        {
            std::ostringstream out;
            out << std::hex << value;
            return out.str();
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            kernel.setNestedWaitHook([this](const std::function<bool()> &done)
                                     { return runNestedUntil(done); });
            reset();
        }

        void reset()
        {
            memory.reset();
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            raisedInterrupts.clear();
            borrowedCycles = 0;
            pendingGuestCallbacks.clear();
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            spuNextSampleCycle = 0;
            audioBuffer.clear();
            totalInstructions = 0;
            eeCycleCarry = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
                pendingDmaInterrupts[dma->irq] = totalCycles + dma->delayCycles;
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "cdvdman"))
            {
                cdvd.advanceCycles(totalCycles);
                const uint64_t completion = cdvd.completionCycle();
                if (call.ordinal == 11u && a0 == 0u && completion > totalCycles)
                {
                    if (kernel.hasCurrentThread())
                        kernel.delayCurrentUntil(completion, cpu);
                    else
                        (void)runNestedUntil([this, completion] { return totalCycles >= completion; });
                }
                if (!cdvd.dispatchImport(call.ordinal, cpu, totalCycles))
                    return ImportDisposition::Missing;
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    pendingGuestCallbacks.emplace(
                        callback->deadlineCycle,
                        ScheduledGuestCallback{
                            callback->address,
                            callback->gp,
                            callback->reason,
                        });
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                return rpc.dispatchSifCmdImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                return rpc.dispatchSifManImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
            log(LogLevel::Warning, out.str());
            setV0(0);
            return ImportDisposition::Missing;
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            if (const auto import = imports.decode(cpu.pc))
            {
                const ImportDisposition disposition = dispatchImport(*import, cpu);
                ++totalInstructions;
                ++totalCycles;
                if (disposition == ImportDisposition::JumpToGuest)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            const uint64_t start = totalInstructions;
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                if (!step(cpu))
                    break;
                if (!servicingDmaInterrupts && (!pendingDmaInterrupts.empty() || !raisedInterrupts.empty()))
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
            }
            activeCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            cpu.gpr[31] = kCallReturnSentinel;
            runCpu(cpu, budget);
            static const bool s_callTrace = std::getenv("PS2X_SPU_TRACE") != nullptr;
            if (s_callTrace && cpu.pc != kCallReturnSentinel)
                log(LogLevel::Info, "[iop:call-incomplete] fn=0x" + toHex(address) + " pc=0x" + toHex(cpu.pc) +
                                        " ra=0x" + toHex(cpu.gpr[31]) + " yielded=" + std::to_string(cpu.yielded) +
                                        " stopped=" + std::to_string(cpu.stopped));
            return cpu.gpr[2];
        }

        // One time slice of a thread. Between CpuSuspendIntr and CpuResumeIntr
        // nothing else may run on the IOP: no interrupt handler, no other
        // thread and no RPC handler (which arrives between two runCycles
        // calls). libsd updates the SPU2 core attribute register that way; the
        // DMA-done handler clearing the transfer bits in the middle had its
        // change overwritten, and every later sceSdVoiceTrans was refused as
        // busy (LCS: endless wait for the music stream after a district load).
        // So a slice that ends inside such a section is extended to its end;
        // the extra cycles are taken off the next runCycles call.
        void runThreadSlice(IopThread &thread, uint32_t instructionBudget)
        {
            runCpu(thread.cpu, instructionBudget);
            if (memory.interruptControl() != 0u)
                return;
            const uint64_t start = totalInstructions;
            while (memory.interruptControl() == 0u && !thread.cpu.yielded && !thread.cpu.stopped &&
                   totalInstructions - start < kMaxMaskedInstructions)
            {
                if (runCpu(thread.cpu, 1u) == 0u)
                    break;
            }
            borrowedCycles += totalInstructions - start;
            // A blocking call or thread exit gives the CPU to other threads,
            // and those do not inherit the mask.
            if (thread.cpu.yielded || thread.cpu.stopped)
                memory.setInterruptControl(1u);
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts || (pendingDmaInterrupts.empty() && raisedInterrupts.empty()))
                return;

            // The transfer itself ends on time; only its handler has to wait
            // while the running code has interrupts suspended.
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second > totalCycles)
                {
                    ++it;
                    continue;
                }
                if (std::find(raisedInterrupts.begin(), raisedInterrupts.end(), it->first) == raisedInterrupts.end())
                    raisedInterrupts.push_back(it->first);
                if (it->first == kSpu2DmaIrq[0])
                    memory.spu2().dmaCompleted(0u);
                else if (it->first == kSpu2DmaIrq[1])
                    memory.spu2().dmaCompleted(1u);
                it = pendingDmaInterrupts.erase(it);
            }
            if (raisedInterrupts.empty() || memory.interruptControl() == 0u)
                return;

            servicingDmaInterrupts = true;
            const std::vector<int> completed = std::exchange(raisedInterrupts, {});
            try
            {
                for (const int irq : completed)
                {
                    const bool handled = intrman.dispatchInterrupt(irq, *this);
                    static const bool s_spuTrace = std::getenv("PS2X_SPU_TRACE") != nullptr;
                    if (s_spuTrace && (irq == kSpu2DmaIrq[0] || irq == kSpu2DmaIrq[1] || irq == Spu2::IrqLine))
                        log(LogLevel::Info, "[spu2:irq] irq=" + std::to_string(irq) + " handled=" + std::to_string(handled));
                }
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            cdvd.advanceCycles(totalCycles);
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty() || memory.interruptControl() == 0u)
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           0u,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        void runCycles(uint64_t cycles) noexcept
        {
            const uint64_t repaid = std::min(borrowedCycles, cycles);
            borrowedCycles -= repaid;
            cycles -= repaid;
            try
            {
                const uint64_t target = totalCycles + cycles;
                while (totalCycles < target)
                {
                    advanceSpu();
                    servicePendingDmaInterrupts();
                    servicePendingGuestCallbacks();
                    timrman.serviceDue(totalCycles, *this);
                    dumpThreadsIfDue();
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(target);
                        if (const uint64_t completion = cdvd.completionCycle(); completion > totalCycles)
                            nextWake = std::min(nextWake, completion);
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        // Idle steps only need to stop at SPU samples while a stream is running;
                        // advanceSpu() catches up on everything else.
                        if (memory.spu2().needsTimelyTicks())
                            nextWake = std::min(nextWake, spuNextSampleCycle + 64u * Spu2::IopCyclesPerSample);
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        continue;
                    }
                    const uint64_t before = totalCycles;
                    runThreadSlice(*next, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                        ++totalCycles;
                }
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
            flushAudio();
        }

        // PS2X_IOP_THREADS: dump IOP thread states every ten emulated seconds.
        // PS2X_IOP_RAM_DUMP=<file>: every two, and the IOP's memory with them
        // (the file holds the latest).
        void dumpThreadsIfDue()
        {
            static const bool s_enabled = std::getenv("PS2X_IOP_THREADS") != nullptr;
            static const char *const s_ramPath = std::getenv("PS2X_IOP_RAM_DUMP");
            if ((!s_enabled && s_ramPath == nullptr) || totalCycles < nextThreadDumpCycle)
                return;
            nextThreadDumpCycle = totalCycles + (s_ramPath != nullptr ? 2ull : 10ull) * 36'864'000ull;
            if (s_ramPath != nullptr)
                if (std::FILE *file = std::fopen(s_ramPath, "wb"))
                {
                    const auto ram = memory.ram();
                    (void)std::fwrite(ram.data(), 1u, ram.size(), file);
                    std::fclose(file);
                }
            std::ostringstream out;
            out << "[iop:threads] t=" << totalCycles / 36'864'000ull << "s";
            for (const IopThread *thread : kernel.threadsInOrder())
                out << " | id=" << thread->id << " st=" << static_cast<int>(thread->state) << " pc=0x" << std::hex
                    << thread->cpu.pc << " entry=0x" << thread->entry << std::dec << " wait=" << thread->waitId
                    << " prio=" << thread->priority << " wake=" << thread->wakeupCount << " ra=0x" << std::hex << thread->cpu.gpr[31] << std::dec;
            out << " | semaphores" << kernel.describeSemaphores() << " | interrupts " << memory.interruptControl()
                << " cycle " << totalCycles << " drive busy until " << cdvd.completionCycle() << " callbacks " << pendingGuestCallbacks.size();
            log(LogLevel::Info, out.str());
        }

        // A blocking wait inside a synchronous guest call (an RPC handler or
        // callback has no IOP thread to park) keeps the rest of the IOP running
        // until the condition holds, e.g. CDSTREAM waiting for its reader thread.
        bool runNestedUntil(const std::function<bool()> &done)
        {
            constexpr uint64_t kNestedWaitLimitCycles = 2ull * 36'864'000ull; // two emulated seconds
            struct InterruptMaskGuard
            {
                IopMemory &memory;
                const uint32_t saved;
                ~InterruptMaskGuard() { memory.setInterruptControl(saved); }
            };
            const InterruptMaskGuard maskGuard{memory, memory.interruptControl()};
            memory.setInterruptControl(1u);
            const uint64_t limit = totalCycles + kNestedWaitLimitCycles;
            while (!done())
            {
                if (totalCycles >= limit)
                    return false;
                advanceSpu();
                servicePendingDmaInterrupts();
                servicePendingGuestCallbacks();
                timrman.serviceDue(totalCycles, *this);
                IopThread *next = kernel.beginNextReady(totalCycles);
                if (!next)
                {
                    uint64_t nextWake = kernel.nextWakeCycle(limit);
                    if (const uint64_t completion = cdvd.completionCycle(); completion > totalCycles)
                        nextWake = std::min(nextWake, completion);
                    for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                        nextWake = std::min(nextWake, completionCycle);
                    if (!pendingGuestCallbacks.empty())
                        nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                    nextWake = timrman.nextEventCycle(nextWake);
                    nextWake = std::min(nextWake, spuNextSampleCycle);
                    totalCycles = std::max(totalCycles + 1u, std::min(limit, nextWake));
                    continue;
                }
                const uint64_t before = totalCycles;
                runThreadSlice(*next, kDefaultSlice);
                kernel.endTimeslice(*next, kThreadReturnSentinel);
                if (totalCycles == before)
                    ++totalCycles;
            }
            return true;
        }

        // On the console the threads an IRX starts run before the load returns
        // to the EE: they have a higher priority than the loader. Without this
        // they waited for the next IOP time slice, and the EE could be faster.
        // LCS loads CDSTREAM.IRX twice; when its init call came before the
        // second copy had registered its RPC server, the first copy got the
        // reader thread and the second all later requests: black screen.
        void letNewThreadsStart(uint32_t base, uint32_t size)
        {
            if (kernel.hasCurrentThread())
                return;
            const uint64_t limit = totalCycles + kIopClockHz / 100u; // 10 ms, for a thread that never waits
            (void)runNestedUntil([this, base, size, limit]
                                 { return totalCycles >= limit || !kernel.hasReadyThreadInRange(base, size); });
        }

        // Runs the SPU2 up to the current IOP cycle (one stereo frame per 768
        // cycles) and queues the interrupts it raised.
        void advanceSpu()
        {
            Spu2 &spu = memory.spu2();
            const auto ram = memory.ram();
            while (spuNextSampleCycle <= totalCycles)
            {
                int16_t left = 0;
                int16_t right = 0;
                spu.tick(ram.data(), ram.size(), left, right);
                audioBuffer.push_back(left);
                audioBuffer.push_back(right);
                spuNextSampleCycle += Spu2::IopCyclesPerSample;

                if (const uint32_t mask = spu.takeDmaIrqMask())
                {
                    if ((mask & 1u) != 0u)
                        pendingDmaInterrupts[kSpu2DmaIrq[0]] = totalCycles;
                    if ((mask & 2u) != 0u)
                        pendingDmaInterrupts[kSpu2DmaIrq[1]] = totalCycles;
                }
                if (spu.takeSpuIrq())
                    pendingDmaInterrupts[Spu2::IrqLine] = totalCycles;
            }
            if (audioBuffer.size() >= 2u * 512u)
                flushAudio();
        }

        void flushAudio()
        {
            if (audioBuffer.empty())
                return;
            host.submitAudio(audioBuffer.data(), static_cast<uint32_t>(audioBuffer.size() / 2u));
            host.noteAudibleVoices(memory.spu2().audibleVoices(0u), memory.spu2().audibleVoices(1u));
            audioBuffer.clear();
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;

            uint32_t args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            const uint32_t startResult = callFunction(module.entry, argumentSize, args, 0u, 0u, module.gp);
            letNewThreadsStart(module.base, module.size);
            if (args)
                freeAllocation(args);
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " size=0x" << modules[result.moduleId].size
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::map<int, uint64_t> pendingDmaInterrupts; // irq -> cycle its transfer ends
        std::vector<int> raisedInterrupts;            // ended, handler not run yet
        uint64_t borrowedCycles = 0;                  // run beyond a slice, see runThreadSlice
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t spuNextSampleCycle = 0;
        uint64_t nextThreadDumpCycle = 0;
        std::vector<int16_t> audioBuffer;
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        const uint64_t total = m_impl->eeCycleCarry + eeCycles;
        const uint64_t iopCycles = total / 8u;
        m_impl->eeCycleCarry = total % 8u;
        if (iopCycles)
            m_impl->runCycles(iopCycles);
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

}
