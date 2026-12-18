// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using Profiler.Tests;
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using TestLibrary;

internal static class RuntimeAsyncStacks
{
    private static readonly Guid ProfilerGuid = new("71BE1C2C-F307-4FEE-8A82-052744D4125A");

    public static int Main(string[] args)
    {
        // The runtime reports Runtime Async ELT state only on x64 and Arm64.
        if (!PlatformDetection.IsICorProfilerEnterLeaveHooksEnabled ||
            RuntimeInformation.ProcessArchitecture is not (Architecture.X64 or Architecture.Arm64))
        {
            return 100;
        }

        if (args.Length > 0 && args[0].Equals("RunTest", StringComparison.OrdinalIgnoreCase))
        {
            return RunTest();
        }

        return ProfilerTestRunner.Run(
            profileePath: Assembly.GetExecutingAssembly().Location,
            testName: "RuntimeAsyncStacks",
            profilerClsid: ProfilerGuid,
            profileeOptions: ProfileeOptions.OptimizationSensitive,
            envVars: new Dictionary<string, string>
            {
                ["DOTNET_RuntimeAsync"] = "1"
            });
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int SyncOuter(int x) => SyncMiddle(x) + 1;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int SyncMiddle(int x) => SyncLeaf(x) * 2;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int SyncLeaf(int x) => x + 3;

    // Optimized code makes the call in tail position a fast tail call. Implicit tail calls are
    // not made from NoInlining methods, so the profiler prevents inlining this method instead.
    private static int TailCaller(int x) => TailCallee(x + 1);

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int TailCallee(int x) => x * 3;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static async Task<int> AsyncOuter(int x)
    {
        int result = await AsyncMiddle(x);
        return result + SyncLeaf(1);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static async Task<int> AsyncMiddle(int x)
    {
        int result = await AsyncLeaf(x);
        return result * 2;
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static async Task<int> AsyncLeaf(int x)
    {
        await Task.Yield();
        int a = SyncLeaf(x);
        await Task.Yield();
        return a + TailCaller(x);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static async Task<int> AsyncNoSuspend(int x)
    {
        await Task.CompletedTask;
        return SyncLeaf(x);
    }

    private static int RunTest()
    {
        int sync = SyncOuter(1);
        int tail = TailCaller(5);
        int async = AsyncOuter(2).GetAwaiter().GetResult();
        int noSuspend = AsyncNoSuspend(4).GetAwaiter().GetResult();

        return sync == 9 && tail == 18 && async == 32 && noSuspend == 7 ? 100 : 1;
    }
}
