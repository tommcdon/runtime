// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#pragma once

#include "../profiler.h"
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

// Maintains a shadow call stack per thread from ELT callbacks and uses ICorProfilerInfo16
// to tell Runtime Async suspensions and resumptions apart from ordinary calls and returns.
class RuntimeAsyncStacksProfiler : public Profiler
{
public:
    RuntimeAsyncStacksProfiler();

    static GUID GetClsid();
    HRESULT STDMETHODCALLTYPE Initialize(IUnknown* pCorProfilerInfoUnk) override;
    HRESULT STDMETHODCALLTYPE Shutdown() override;
    HRESULT STDMETHODCALLTYPE JITCompilationFinished(
        FunctionID functionId, HRESULT hrStatus, BOOL fIsSafeToBlock) override;
    HRESULT STDMETHODCALLTYPE ExceptionUnwindFunctionEnter(FunctionID functionId) override;
    HRESULT STDMETHODCALLTYPE JITInlining(FunctionID callerId, FunctionID calleeId, BOOL* pfShouldInline) override;

    void Enter(FunctionID functionId, COR_PRF_ELT_INFO eltInfo);
    void Leave(FunctionID functionId, COR_PRF_ELT_INFO eltInfo);
    void Tailcall(FunctionID functionId, COR_PRF_ELT_INFO eltInfo);

    static RuntimeAsyncStacksProfiler* Instance() { return s_instance; }

private:
    struct FunctionStats
    {
        std::string name;
        DWORD asyncFlags = 0;
        FunctionID counterpart = 0;
        int initialEnters = 0;
        int resumes = 0;
        int suspends = 0;
        int completions = 0;
        int tailcalls = 0;
    };

    // Fields of System.Runtime.CompilerServices.Continuation read from the object.
    struct ContinuationInfo
    {
        ClassID classId = 0;
        SIZE_T size = 0;
        ObjectID next = 0;
        UINT_PTR resumeInfo = 0;
        UINT_PTR diagnosticIP = 0;
        UINT32 flags = 0;
        INT32 state = 0;
        FunctionID diagnosticFunction = 0;
    };

    // A suspension is matched to its resumption by function, resume point and state.
    typedef std::tuple<FunctionID, UINT_PTR, INT32> SuspensionKey;

    void Pop(FunctionID functionId, const char* callback);
    void RecordFailure(const char* format, ...);
    bool ReadContinuation(ObjectID continuation, ContinuationInfo* info);
    void ResolveContinuationLayout(ModuleID coreLibModuleId);
    std::string GetName(FunctionID functionId);
    FunctionStats* FindTracked(FunctionID functionId);
    FunctionStats* FindTracked(const char* name, bool asyncVariant);
    ModuleID GetModuleId(FunctionID functionId);

    static RuntimeAsyncStacksProfiler* s_instance;

    ICorProfilerInfo16* _info16;
    std::mutex _lock;
    std::unordered_map<FunctionID, FunctionStats> _tracked;
    std::map<SuspensionKey, int> _pendingSuspensions;

    std::atomic<bool> _layoutResolved;
    ULONG _offsetNext;
    ULONG _offsetResumeInfo;
    ULONG _offsetFlags;
    ULONG _offsetState;

    std::atomic<int> _failures;
    std::atomic<int> _shadowStackChecks;
    std::atomic<int> _resumes;
    std::atomic<int> _suspends;
    std::atomic<int> _continuationReads;
    std::atomic<int> _unwinds;
    std::atomic<int> _asyncFunctionsSwept;
    std::atomic<int> _asyncOnlyFunctionsSwept;
};
