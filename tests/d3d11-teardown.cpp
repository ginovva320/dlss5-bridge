// The game's NGX teardown against an evaluate still in flight. The evaluate is
// held inside its forward, which is under the same lock as the bridge's frame
// that reads the game's parameter block. WARP only for ForwardCreate's context.
#include "../src/dlss5-bridge.cpp"
#define EXPECT(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static Hook g_eval_hook, g_create_hook, g_release_hook, g_shutdown_hook, g_shutdown1_hook;
static HANDLE g_entered, g_proceed;
static volatile LONG g_eval_done, g_released, g_release_saw_done = -1, g_forwarded;

static NVSDK_NGX_Result FakeRelease(NVSDK_NGX_Handle *)
{
    g_release_saw_done = g_eval_done;
    InterlockedIncrement(&g_released);
    return NGX_SUCCESS;
}

static NVSDK_NGX_Result Release(NVSDK_NGX_Handle *f)
{
    return ForwardTeardown(g_release_hook, false, [f](void *t)
        { return reinterpret_cast<PFN_ReleaseFeature>(t)(f); });
}

static NVSDK_NGX_Result SlowEvaluate(ID3D11DeviceContext *, const NVSDK_NGX_Handle *,
                                     const NVSDK_NGX_Parameter *, void *)
{
    SetEvent(g_entered);
    WaitForSingleObject(g_proceed, INFINITE);
    InterlockedExchange(&g_eval_done, 1);
    return NGX_SUCCESS;
}

static NVSDK_NGX_Result ReleasingEvaluate(ID3D11DeviceContext *, const NVSDK_NGX_Handle *h,
                                          const NVSDK_NGX_Parameter *, void *)
{ return Release(const_cast<NVSDK_NGX_Handle *>(h)); }

static NVSDK_NGX_Result CountingEvaluate(ID3D11DeviceContext *, const NVSDK_NGX_Handle *,
                                         const NVSDK_NGX_Parameter *, void *)
{ InterlockedIncrement(&g_forwarded); return NGX_SUCCESS; }

static NVSDK_NGX_Result FakeShutdown1(ID3D11Device *) { return NGX_SUCCESS; }

// Shutdown implemented as a call to Shutdown1, both hooked.
static NVSDK_NGX_Result FakeShutdown()
{
    return ForwardTeardown(g_shutdown1_hook, true, [](void *t)
        { return reinterpret_cast<PFN_Shutdown1>(t)(nullptr); });
}

static NVSDK_NGX_Handle g_created;
static NVSDK_NGX_Result FakeCreate(ID3D11DeviceContext *, int, NVSDK_NGX_Parameter *,
                                   NVSDK_NGX_Handle **out)
{ *out = &g_created; return NGX_SUCCESS; }

struct EvalArgs { ID3D11DeviceContext *ctx; const NVSDK_NGX_Handle *h; const NVSDK_NGX_Parameter *p; };
static DWORD WINAPI EvalThread(void *a)
{
    const EvalArgs *e = static_cast<const EvalArgs *>(a);
    ForwardEvaluate(g_eval_hook, "test", e->ctx, e->h, e->p, nullptr);
    return 0;
}
static DWORD WINAPI ReleaseThread(void *h)
{ Release(static_cast<NVSDK_NGX_Handle *>(h)); return 0; }

// A deadlock is the failure this guards against; report it rather than hang CI.
static DWORD WINAPI Watchdog(void *)
{
    Sleep(30000);
    puts("FAIL: deadlock, the test did not finish in 30 s");
    ExitProcess(1);
}

int main()
{
    InitializeCriticalSection(&g_log_cs);
    InitializeCriticalSection(&g_bridge_cs);
    strcpy_s(g_log_path, "NUL");
    CloseHandle(CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr));

    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    EXPECT(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx)));

    SynthParams params;
    NVSDK_NGX_Handle other = {}, game = {};
    g_other_feature[g_other_feature_count++] = &other;
    g_release_hook.original   = reinterpret_cast<void *>(&FakeRelease);
    g_shutdown_hook.original  = reinterpret_cast<void *>(&FakeShutdown);
    g_shutdown1_hook.original = reinterpret_cast<void *>(&FakeShutdown1);
    g_create_hook.original    = reinterpret_cast<void *>(&FakeCreate);

    g_eval_hook.original = reinterpret_cast<void *>(&SlowEvaluate);
    g_entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_proceed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    EvalArgs args = { ctx, &other, &params };
    HANDLE eval = CreateThread(nullptr, 0, EvalThread, &args, 0, nullptr);
    EXPECT(WaitForSingleObject(g_entered, 5000) == WAIT_OBJECT_0);
    HANDLE release = CreateThread(nullptr, 0, ReleaseThread, &other, 0, nullptr);
    EXPECT(WaitForSingleObject(release, 200) == WAIT_TIMEOUT);
    EXPECT(g_released == 0);
    SetEvent(g_proceed);
    EXPECT(WaitForSingleObject(eval, 5000) == WAIT_OBJECT_0);
    EXPECT(WaitForSingleObject(release, 5000) == WAIT_OBJECT_0);
    EXPECT(g_released == 1 && g_release_saw_done == 1);
    puts("PASS: a release from another thread waits for the evaluate in flight");

    g_eval_hook.original = reinterpret_cast<void *>(&ReleasingEvaluate);
    ForwardEvaluate(g_eval_hook, "test", ctx, &other, &params, nullptr);
    EXPECT(g_released == 2);
    EXPECT(g_ngx_down == 0);
    EXPECT(ForwardTeardown(g_shutdown_hook, true, [](void *t)
        { return reinterpret_cast<PFN_Shutdown>(t)(); }) == NGX_SUCCESS);
    EXPECT(g_ngx_down == 1);
    puts("PASS: teardown inside an evaluate or another teardown passes straight through");

    g_eval_hook.original = reinterpret_cast<void *>(&CountingEvaluate);
    const LONG evaluates = g_eval_count;
    ForwardEvaluate(g_eval_hook, "test", ctx, &game, &params, nullptr);
    EXPECT(g_forwarded == 1 && g_eval_count == evaluates);
    NVSDK_NGX_Handle *created = nullptr;
    EXPECT(ForwardCreate(g_create_hook, ctx, 1, &params, &created) == NGX_SUCCESS);
    EXPECT(created == &g_created && g_ngx_down == 0);
    puts("PASS: after Shutdown evaluates are forwarded untouched until a new create");

    ctx->Release();
    dev->Release();
    return 0;
}
