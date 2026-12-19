// A thread that deletes itself (ExitDeleteThread): the dispatcher is still in the thread's frame as the guest stops
// (runFrame writes the frame's status and `ran` after it), so neither the thread nor its frame may be freed before the
// next dispatch. operator delete is replaced here: freeing the frame or thread being run fails the test.
#include "bozo/ee/dispatcher.h"
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
using namespace bozo::ee;

namespace
{
    Dispatcher *g_dispatcher = nullptr;
    int g_freedWhileRun = 0;
}

void *operator new(std::size_t n)
{
    if (void *p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void operator delete(void *p) noexcept
{
    if (p && g_dispatcher && (p == g_dispatcher->currentFrame() || p == g_dispatcher->currentThread()))
        ++g_freedWhileRun;
    std::free(p);
}
void operator delete(void *p, std::size_t) noexcept { operator delete(p); }

namespace
{
    void check(bool ok, const char *what)
    {
        if (!ok)
            throw std::runtime_error(what);
    }
    struct Done
    {
    };
    struct TestHost final : Host
    {
        void libraryCall(Dispatcher &, R5900Context *, uint32_t) override { throw std::runtime_error("library"); }
        void vu0Microprogram(Dispatcher &, R5900Context *, uint32_t) override { throw std::runtime_error("VU"); }
        void ioRead(Dispatcher &, R5900Context *, uint32_t, uint32_t, uint64_t[2]) override { throw std::runtime_error("IO"); }
        void ioWrite(Dispatcher &, R5900Context *, uint32_t, uint32_t, const uint64_t[2]) override { throw std::runtime_error("IO"); }
        void fault(Dispatcher &, R5900Context *, const std::string &s) override { throw std::runtime_error(s); }
        void idle(Dispatcher &, uint64_t, uint64_t) override { throw Done{}; } // every thread gone
    };
    // Both threads end with ExitDeleteThread (bound at 0x200000), which does not return.
    void exitDeleting(uint8_t *ram, R5900Context *ctx, Runtime *rt)
    {
        ctx->r[31].uw[0] = ctx->pc + 8;
        bozo_call_indirect(ram, ctx, rt, 0x200000);
        throw std::runtime_error("ExitDeleteThread returned");
    }
} // namespace

int main()
{
    try
    {
        TestHost host;
        Dispatcher d(host);
        const BozoFunctionEntry functions[] = {{0x100000, exitDeleting}, {0x100100, exitDeleting}};
        const BozoResumeEntry resumes[] = {{0x100000, 0x100010, exitDeleting}, {0x100100, 0x100110, exitDeleting}};
        d.setFunctions(functions, 2, resumes, 2);
        d.bindKernelCall(0x200000, KernelCall::ExitDeleteThread);
        d.boot(0x100000, 0x1fff000);
        const int worker = d.kernel().createThread(0x100100, 0x180000, 0x1000, 1, 0, 0, 0);
        d.kernel().startThread(worker, 0, false);
        g_dispatcher = &d;
        try
        {
            d.run();
            check(false, "the run did not end");
        }
        catch (const Done &)
        {
        }
        g_dispatcher = nullptr;
        check(g_freedWhileRun == 0, "a thread or frame was freed while the dispatcher ran it");
        check(!d.kernel().thread(1) && !d.kernel().thread(worker), "ExitDeleteThread left a thread");
        // TerminateThread of another thread with a handler stacked on it: the thread kept, its handler frames dropped.
        Kernel k;
        k.boot(0x100000, 0x1fff000);
        const int other = k.createThread(0x100100, 0x180000, 0x1000, 1, 0, 0, 0);
        k.startThread(other, 0, false);
        k.thread(other)->frames.push_back(std::make_unique<Frame>());
        check(k.terminateThread(other, false, true) == 0, "iTerminateThread failed");
        check(k.thread(other) && k.thread(other)->depth() == 0 && k.thread(other)->state == ThreadState::Dormant,
              "iTerminateThread left the thread's handlers");
        k.releaseRetired();
        check(k.deleteThread(other, false) == 0 && !k.thread(other), "DeleteThread left the thread");
        std::puts("ExitDeleteThread, TerminateThread and DeleteThread free nothing the dispatcher still runs");
        return 0;
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
