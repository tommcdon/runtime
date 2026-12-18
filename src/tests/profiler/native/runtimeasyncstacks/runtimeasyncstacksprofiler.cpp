// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "runtimeasyncstacksprofiler.h"
#include <cstdarg>

namespace
{
struct Frame
{
    FunctionID functionId;
    bool resumed;
};

thread_local std::vector<Frame> t_shadowStack;

const int MaxReportedFailures = 20;

void STDMETHODCALLTYPE EnterStub(FunctionIDOrClientID functionId, COR_PRF_ELT_INFO eltInfo)
{
    SHUTDOWNGUARD_RETVOID();
    RuntimeAsyncStacksProfiler::Instance()->Enter(functionId.functionID, eltInfo);
}

void STDMETHODCALLTYPE LeaveStub(FunctionIDOrClientID functionId, COR_PRF_ELT_INFO eltInfo)
{
    SHUTDOWNGUARD_RETVOID();
    RuntimeAsyncStacksProfiler::Instance()->Leave(functionId.functionID, eltInfo);
}

void STDMETHODCALLTYPE TailcallStub(FunctionIDOrClientID functionId, COR_PRF_ELT_INFO eltInfo)
{
    SHUTDOWNGUARD_RETVOID();
    RuntimeAsyncStacksProfiler::Instance()->Tailcall(functionId.functionID, eltInfo);
}

std::string ToNarrow(const std::wstring& value)
{
    std::string result;
    for (wchar_t ch : value)
    {
        result.push_back(ch < 0x80 ? (char)ch : '?');
    }
    return result;
}

const char* const TrackedNames[] = {
    "SyncOuter", "SyncMiddle", "SyncLeaf", "TailCaller", "TailCallee",
    "AsyncOuter", "AsyncMiddle", "AsyncLeaf", "AsyncNoSuspend"};
}

RuntimeAsyncStacksProfiler* RuntimeAsyncStacksProfiler::s_instance = nullptr;

RuntimeAsyncStacksProfiler::RuntimeAsyncStacksProfiler()
    : Profiler(),
      _info16(nullptr),
      _layoutResolved(false),
      _offsetNext(0),
      _offsetResumeInfo(0),
      _offsetFlags(0),
      _offsetState(0),
      _failures(0),
      _shadowStackChecks(0),
      _resumes(0),
      _suspends(0),
      _continuationReads(0),
      _unwinds(0),
      _asyncFunctionsSwept(0),
      _asyncOnlyFunctionsSwept(0)
{
}

GUID RuntimeAsyncStacksProfiler::GetClsid()
{
    // {71BE1C2C-F307-4FEE-8A82-052744D4125A}
    GUID clsid = {0x71be1c2c, 0xf307, 0x4fee, {0x8a, 0x82, 0x05, 0x27, 0x44, 0xd4, 0x12, 0x5a}};
    return clsid;
}

HRESULT RuntimeAsyncStacksProfiler::Initialize(IUnknown* pCorProfilerInfoUnk)
{
    HRESULT hr = Profiler::Initialize(pCorProfilerInfoUnk);
    if (FAILED(hr))
    {
        return hr;
    }

    hr = pCorProfilerInfoUnk->QueryInterface(__uuidof(ICorProfilerInfo16), reinterpret_cast<void**>(&_info16));
    if (FAILED(hr))
    {
        printf("RuntimeAsyncStacksProfiler: FAIL QueryInterface(ICorProfilerInfo16) hr=0x%08x\n", (unsigned)hr);
        return hr;
    }

    s_instance = this;

    hr = pCorProfilerInfo->SetEventMask2(
        COR_PRF_MONITOR_ENTERLEAVE | COR_PRF_MONITOR_JIT_COMPILATION | COR_PRF_MONITOR_EXCEPTIONS |
            COR_PRF_ENABLE_FRAME_INFO,
        0);
    if (FAILED(hr))
    {
        return hr;
    }

    return pCorProfilerInfo->SetEnterLeaveFunctionHooks3WithInfo(EnterStub, LeaveStub, TailcallStub);
}

ModuleID RuntimeAsyncStacksProfiler::GetModuleId(FunctionID functionId)
{
    ClassID classId = 0;
    ModuleID moduleId = 0;
    mdToken token = 0;
    ULONG32 typeArgumentCount = 0;
    ClassID typeArguments[SHORT_LENGTH];

    HRESULT hr = pCorProfilerInfo->GetFunctionInfo2(
        functionId, 0, &classId, &moduleId, &token, SHORT_LENGTH, &typeArgumentCount, typeArguments);
    return SUCCEEDED(hr) ? moduleId : 0;
}

HRESULT RuntimeAsyncStacksProfiler::JITCompilationFinished(
    FunctionID functionId, HRESULT hrStatus, BOOL fIsSafeToBlock)
{
    SHUTDOWNGUARD();

    if (FAILED(hrStatus))
    {
        return S_OK;
    }

    ModuleID moduleId = GetModuleId(functionId);
    if (moduleId == 0)
    {
        return S_OK;
    }

    // Every function, including async-only CoreLib helpers with no Task-returning
    // counterpart, must be describable.
    DWORD sweepFlags = 0;
    FunctionID sweepCounterpart = 0;
    HRESULT sweepHr = _info16->GetFunctionAsyncInfo(functionId, &sweepFlags, &sweepCounterpart);
    if (FAILED(sweepHr))
    {
        RecordFailure("GetFunctionAsyncInfo sweep hr=0x%08x for %s", (unsigned)sweepHr, GetName(functionId).c_str());
    }
    else if ((sweepFlags & COR_PRF_FUNCTION_ASYNC_CALL) != 0)
    {
        _asyncFunctionsSwept++;
        if ((sweepFlags & COR_PRF_FUNCTION_ASYNC_VARIANT) == 0)
        {
            _asyncOnlyFunctionsSwept++;
        }
    }

    std::wstring moduleName = GetModuleIDName(moduleId).ToWString();
    if (!_layoutResolved && moduleName.find(L"System.Private.CoreLib") != std::wstring::npos)
    {
        // Resolving the layout may load a type, which is not allowed from inside ELT callbacks.
        ResolveContinuationLayout(moduleId);
        return S_OK;
    }

    if (moduleName.find(L"runtimeasyncstacks") == std::wstring::npos)
    {
        return S_OK;
    }

    std::string name = ToNarrow(GetFunctionIDName(functionId).ToWString());
    bool tracked = false;
    for (const char* trackedName : TrackedNames)
    {
        tracked |= name == trackedName;
    }
    if (!tracked)
    {
        return S_OK;
    }

    DWORD asyncFlags = 0;
    FunctionID counterpart = 0;
    HRESULT hr = _info16->GetFunctionAsyncInfo(functionId, &asyncFlags, &counterpart);
    if (FAILED(hr))
    {
        RecordFailure("GetFunctionAsyncInfo(%s) hr=0x%08x", name.c_str(), (unsigned)hr);
        return S_OK;
    }

    printf("RuntimeAsyncStacksProfiler: JIT %s flags=0x%x counterpart=%s\n",
           name.c_str(), (unsigned)asyncFlags, counterpart != 0 ? "yes" : "no");

    std::lock_guard<std::mutex> guard(_lock);
    FunctionStats& stats = _tracked[functionId];
    stats.name = name;
    stats.asyncFlags = asyncFlags;
    stats.counterpart = counterpart;
    return S_OK;
}

void RuntimeAsyncStacksProfiler::ResolveContinuationLayout(ModuleID coreLibModuleId)
{
    COMPtrHolder<IMetaDataImport> metadata;
    HRESULT hr = pCorProfilerInfo->GetModuleMetaData(
        coreLibModuleId, ofRead, IID_IMetaDataImport, (IUnknown**)&metadata);
    if (FAILED(hr))
    {
        return;
    }

    mdTypeDef typeDef = mdTypeDefNil;
    hr = metadata->FindTypeDefByName(WCHAR("System.Runtime.CompilerServices.Continuation"), mdTokenNil, &typeDef);
    if (FAILED(hr))
    {
        return;
    }

    ClassID classId = 0;
    hr = pCorProfilerInfo->GetClassFromToken(coreLibModuleId, typeDef, &classId);
    if (FAILED(hr))
    {
        return;
    }

    COR_FIELD_OFFSET offsets[16];
    ULONG fieldCount = 0;
    ULONG classSize = 0;
    hr = pCorProfilerInfo->GetClassLayout(classId, offsets, 16, &fieldCount, &classSize);
    if (FAILED(hr))
    {
        RecordFailure("GetClassLayout(Continuation) hr=0x%08x", (unsigned)hr);
        return;
    }

    ULONG offsetNext = 0;
    ULONG offsetResumeInfo = 0;
    ULONG offsetFlags = 0;
    ULONG offsetState = 0;

    int found = 0;
    for (ULONG i = 0; i < fieldCount; i++)
    {
        WCHAR fieldName[STR_LENGTH];
        ULONG fieldNameLength = 0;
        hr = metadata->GetFieldProps(offsets[i].ridOfField, nullptr, fieldName, STR_LENGTH, &fieldNameLength,
                                     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr))
        {
            continue;
        }

        std::string name = ToNarrow(String(fieldName).ToWString());
        if (name == "Next") { offsetNext = offsets[i].ulOffset; found++; }
        else if (name == "ResumeInfo") { offsetResumeInfo = offsets[i].ulOffset; found++; }
        else if (name == "Flags") { offsetFlags = offsets[i].ulOffset; found++; }
        else if (name == "State") { offsetState = offsets[i].ulOffset; found++; }
    }

    if (found != 4)
    {
        RecordFailure("Continuation layout found %d of 4 fields", found);
        return;
    }

    std::lock_guard<std::mutex> guard(_lock);
    if (_layoutResolved)
    {
        return;
    }

    _offsetNext = offsetNext;
    _offsetResumeInfo = offsetResumeInfo;
    _offsetFlags = offsetFlags;
    _offsetState = offsetState;
    printf("RuntimeAsyncStacksProfiler: Continuation layout Next=%u ResumeInfo=%u Flags=%u State=%u\n",
           (unsigned)_offsetNext, (unsigned)_offsetResumeInfo, (unsigned)_offsetFlags, (unsigned)_offsetState);
    _layoutResolved = true;
}

bool RuntimeAsyncStacksProfiler::ReadContinuation(ObjectID continuation, ContinuationInfo* info)
{
    if (!_layoutResolved || continuation == 0)
    {
        return false;
    }

    // The object cannot move while the ELT callback is running. DiagnosticIP is null for
    // continuations the runtime builds by hand rather than JIT-generated suspension code.
    BYTE* object = reinterpret_cast<BYTE*>(continuation);
    pCorProfilerInfo->GetClassFromObject(continuation, &info->classId);
    pCorProfilerInfo->GetObjectSize2(continuation, &info->size);
    info->next = *reinterpret_cast<ObjectID*>(object + _offsetNext);
    info->resumeInfo = *reinterpret_cast<UINT_PTR*>(object + _offsetResumeInfo);
    info->flags = *reinterpret_cast<UINT32*>(object + _offsetFlags);
    info->state = *reinterpret_cast<INT32*>(object + _offsetState);

    // ResumeInfo is { Resume, DiagnosticIP }.
    if (info->resumeInfo != 0)
    {
        info->diagnosticIP = reinterpret_cast<UINT_PTR*>(info->resumeInfo)[1];
    }
    if (info->diagnosticIP != 0)
    {
        pCorProfilerInfo->GetFunctionFromIP(reinterpret_cast<LPCBYTE>(info->diagnosticIP), &info->diagnosticFunction);
    }

    _continuationReads++;
    return true;
}

RuntimeAsyncStacksProfiler::FunctionStats* RuntimeAsyncStacksProfiler::FindTracked(FunctionID functionId)
{
    auto it = _tracked.find(functionId);
    return it == _tracked.end() ? nullptr : &it->second;
}

RuntimeAsyncStacksProfiler::FunctionStats* RuntimeAsyncStacksProfiler::FindTracked(const char* name, bool asyncVariant)
{
    for (auto& entry : _tracked)
    {
        bool isAsyncVariant = (entry.second.asyncFlags & COR_PRF_FUNCTION_ASYNC_VARIANT) != 0;
        if (entry.second.name == name && isAsyncVariant == asyncVariant)
        {
            return &entry.second;
        }
    }
    return nullptr;
}

std::string RuntimeAsyncStacksProfiler::GetName(FunctionID functionId)
{
    return functionId == 0 ? std::string("<none>") : ToNarrow(GetFunctionIDName(functionId).ToWString());
}

void RuntimeAsyncStacksProfiler::RecordFailure(const char* format, ...)
{
    int failure = _failures++;
    if (failure >= MaxReportedFailures)
    {
        return;
    }

    va_list args;
    va_start(args, format);
    printf("RuntimeAsyncStacksProfiler: FAIL ");
    vprintf(format, args);
    printf("\n");
    fflush(stdout);
    va_end(args);
}

void RuntimeAsyncStacksProfiler::Enter(FunctionID functionId, COR_PRF_ELT_INFO eltInfo)
{
    COR_PRF_ELT_ASYNC_STATE state = COR_PRF_ELT_ASYNC_NONE;
    ObjectID continuation = 0;
    HRESULT hr = _info16->GetELTAsyncState(functionId, eltInfo, &state, &continuation);
    if (FAILED(hr) || state == COR_PRF_ELT_ASYNC_SUSPEND)
    {
        RecordFailure("Enter GetELTAsyncState hr=0x%08x state=%d", (unsigned)hr, (int)state);
    }

    t_shadowStack.push_back({functionId, state == COR_PRF_ELT_ASYNC_RESUME});

    ContinuationInfo info;
    if (state == COR_PRF_ELT_ASYNC_RESUME)
    {
        _resumes++;
        if (continuation == 0 || !ReadContinuation(continuation, &info))
        {
            RecordFailure("resume of %s without a readable continuation", GetName(functionId).c_str());
        }
        else if (info.diagnosticIP != 0 && info.diagnosticFunction != functionId)
        {
            RecordFailure("resume of %s has a continuation for %s",
                          GetName(functionId).c_str(), GetName(info.diagnosticFunction).c_str());
        }
    }

    std::lock_guard<std::mutex> guard(_lock);
    if (state == COR_PRF_ELT_ASYNC_RESUME && info.resumeInfo != 0)
    {
        auto pending = _pendingSuspensions.find(SuspensionKey(functionId, info.resumeInfo, info.state));
        if (pending == _pendingSuspensions.end() || pending->second == 0)
        {
            RecordFailure("resume of %s state=%d has no matching suspension", GetName(functionId).c_str(), info.state);
        }
        else
        {
            pending->second--;
        }
    }

    FunctionStats* stats = FindTracked(functionId);
    if (stats == nullptr)
    {
        return;
    }

    if (state == COR_PRF_ELT_ASYNC_RESUME)
    {
        stats->resumes++;
        printf("RuntimeAsyncStacksProfiler: RESUME %s depth=%zu state=%d flags=0x%x size=%zu next=%s\n",
               stats->name.c_str(), t_shadowStack.size(), info.state, (unsigned)info.flags,
               (size_t)info.size, info.next != 0 ? "yes" : "no");
    }
    else
    {
        stats->initialEnters++;
    }
}

void RuntimeAsyncStacksProfiler::Pop(FunctionID functionId, const char* callback)
{
    _shadowStackChecks++;
    if (t_shadowStack.empty())
    {
        RecordFailure("%s of %s with an empty shadow stack", callback, GetName(functionId).c_str());
        return;
    }

    FunctionID top = t_shadowStack.back().functionId;
    if (top != functionId)
    {
        RecordFailure("%s of %s but the shadow stack top is %s", callback,
                      GetName(functionId).c_str(), GetName(top).c_str());
        return;
    }

    t_shadowStack.pop_back();
}

void RuntimeAsyncStacksProfiler::Leave(FunctionID functionId, COR_PRF_ELT_INFO eltInfo)
{
    COR_PRF_ELT_ASYNC_STATE state = COR_PRF_ELT_ASYNC_NONE;
    ObjectID continuation = 0;
    HRESULT hr = _info16->GetELTAsyncState(functionId, eltInfo, &state, &continuation);
    if (FAILED(hr) || state == COR_PRF_ELT_ASYNC_RESUME)
    {
        RecordFailure("Leave GetELTAsyncState hr=0x%08x state=%d", (unsigned)hr, (int)state);
    }

    Pop(functionId, state == COR_PRF_ELT_ASYNC_SUSPEND ? "suspend" : "leave");

    ContinuationInfo info;
    if (state == COR_PRF_ELT_ASYNC_SUSPEND)
    {
        _suspends++;
        if (continuation == 0 || !ReadContinuation(continuation, &info))
        {
            RecordFailure("suspension of %s without a readable continuation", GetName(functionId).c_str());
        }
    }

    std::lock_guard<std::mutex> guard(_lock);
    FunctionStats* stats = FindTracked(functionId);

    // CoreLib helpers can forward a callee's continuation when they suspend, so only the
    // test's own methods must suspend with their own continuation.
    bool ownsContinuation = info.diagnosticIP != 0 && info.diagnosticFunction == functionId;
    if (state == COR_PRF_ELT_ASYNC_SUSPEND && stats != nullptr && !ownsContinuation)
    {
        RecordFailure("suspension of %s has a continuation for %s",
                      stats->name.c_str(), GetName(info.diagnosticFunction).c_str());
    }
    if (state == COR_PRF_ELT_ASYNC_SUSPEND && ownsContinuation)
    {
        _pendingSuspensions[SuspensionKey(functionId, info.resumeInfo, info.state)]++;
    }

    if (stats == nullptr)
    {
        return;
    }

    if (state == COR_PRF_ELT_ASYNC_SUSPEND)
    {
        stats->suspends++;
        printf("RuntimeAsyncStacksProfiler: SUSPEND %s depth=%zu state=%d flags=0x%x size=%zu next=%s\n",
               stats->name.c_str(), t_shadowStack.size(), info.state, (unsigned)info.flags,
               (size_t)info.size, info.next != 0 ? "yes" : "no");
    }
    else
    {
        stats->completions++;
    }
}

void RuntimeAsyncStacksProfiler::Tailcall(FunctionID functionId, COR_PRF_ELT_INFO eltInfo)
{
    COR_PRF_ELT_ASYNC_STATE state = COR_PRF_ELT_ASYNC_NONE;
    ObjectID continuation = 0;
    HRESULT hr = _info16->GetELTAsyncState(functionId, eltInfo, &state, &continuation);
    if (FAILED(hr) || state != COR_PRF_ELT_ASYNC_NONE || continuation != 0)
    {
        RecordFailure("Tailcall GetELTAsyncState hr=0x%08x state=%d", (unsigned)hr, (int)state);
    }

    Pop(functionId, "tailcall");

    std::lock_guard<std::mutex> guard(_lock);
    FunctionStats* stats = FindTracked(functionId);
    if (stats != nullptr)
    {
        stats->tailcalls++;
    }
}

HRESULT RuntimeAsyncStacksProfiler::JITInlining(FunctionID callerId, FunctionID calleeId, BOOL* pfShouldInline)
{
    SHUTDOWNGUARD();

    // TailCaller must stay a real frame so its fast tail call reaches the Tailcall hook.
    ModuleID moduleId = GetModuleId(calleeId);
    if (moduleId != 0 &&
        GetModuleIDName(moduleId).ToWString().find(L"runtimeasyncstacks") != std::wstring::npos &&
        GetName(calleeId) == "TailCaller")
    {
        *pfShouldInline = FALSE;
    }

    return S_OK;
}

HRESULT RuntimeAsyncStacksProfiler::ExceptionUnwindFunctionEnter(FunctionID functionId)
{
    SHUTDOWNGUARD();

    // Frames unwound by an exception get no Leave callback.
    if (!t_shadowStack.empty() && t_shadowStack.back().functionId == functionId)
    {
        _unwinds++;
        t_shadowStack.pop_back();
    }

    return S_OK;
}

HRESULT RuntimeAsyncStacksProfiler::Shutdown()
{
    HRESULT hr = Profiler::Shutdown();
    s_instance = nullptr;

    struct Expectation
    {
        const char* name;
        bool asyncVariant;
        int initialEnters;
        int resumes;
        int suspends;
        int completions;
        int tailcalls;
    };

    // See runtimeasyncstacks.cs for the call graph these describe.
    const Expectation expectations[] = {
        {"SyncOuter", false, 1, 0, 0, 1, 0},
        {"SyncMiddle", false, 1, 0, 0, 1, 0},
        {"SyncLeaf", false, 4, 0, 0, 4, 0},
        {"TailCaller", false, 2, 0, 0, 0, 2},
        {"TailCallee", false, 2, 0, 0, 2, 0},
        {"AsyncOuter", false, 1, 0, 0, 1, 0},
        {"AsyncOuter", true, 1, 1, 1, 1, 0},
        {"AsyncMiddle", true, 1, 1, 1, 1, 0},
        {"AsyncLeaf", true, 1, 2, 2, 1, 0},
        {"AsyncNoSuspend", false, 1, 0, 0, 1, 0},
        {"AsyncNoSuspend", true, 1, 0, 0, 1, 0},
    };

    bool passed = SUCCEEDED(hr);
    {
        std::lock_guard<std::mutex> guard(_lock);
        for (const Expectation& expected : expectations)
        {
            FunctionStats* stats = FindTracked(expected.name, expected.asyncVariant);
            if (stats == nullptr)
            {
                printf("RuntimeAsyncStacksProfiler: %s%s was not tracked\n",
                       expected.name, expected.asyncVariant ? " (async variant)" : "");
                passed = false;
                continue;
            }

            bool matches = stats->initialEnters == expected.initialEnters &&
                           stats->resumes == expected.resumes &&
                           stats->suspends == expected.suspends &&
                           stats->completions == expected.completions &&
                           stats->tailcalls == expected.tailcalls;
            printf("RuntimeAsyncStacksProfiler: %s%s flags=0x%x enters=%d resumes=%d suspends=%d completions=%d tailcalls=%d%s\n",
                   expected.name, expected.asyncVariant ? " (async variant)" : "", (unsigned)stats->asyncFlags,
                   stats->initialEnters, stats->resumes, stats->suspends, stats->completions, stats->tailcalls,
                   matches ? "" : " MISMATCH");
            passed &= matches;

            // The async variant and the Task-returning method must name each other as
            // counterparts when both have been compiled.
            if (stats->name.rfind("Async", 0) == 0)
            {
                FunctionStats* other = FindTracked(expected.name, !expected.asyncVariant);
                bool linked = stats->counterpart != 0 &&
                              (other == nullptr || FindTracked(stats->counterpart) == other);
                if (!linked)
                {
                    printf("RuntimeAsyncStacksProfiler: %s counterpart is not linked\n", expected.name);
                    passed = false;
                }
            }
        }

        int unmatched = 0;
        for (const auto& pending : _pendingSuspensions)
        {
            FunctionStats* stats = FindTracked(std::get<0>(pending.first));
            if (stats != nullptr)
            {
                unmatched += pending.second;
            }
        }
        if (unmatched != 0)
        {
            printf("RuntimeAsyncStacksProfiler: %d suspensions were never resumed\n", unmatched);
            passed = false;
        }
    }

    printf("RuntimeAsyncStacksProfiler: failures=%d shadowStackChecks=%d resumes=%d suspends=%d continuationReads=%d unwinds=%d asyncSwept=%d asyncOnlySwept=%d\n",
           _failures.load(), _shadowStackChecks.load(), _resumes.load(), _suspends.load(),
           _continuationReads.load(), _unwinds.load(), _asyncFunctionsSwept.load(), _asyncOnlyFunctionsSwept.load());

    passed &= _failures == 0 && _layoutResolved && _resumes > 0 && _suspends > 0;
    printf(passed ? "PROFILER TEST PASSES\n" : "PROFILER TEST FAILED\n");
    fflush(stdout);

    if (_info16 != nullptr)
    {
        _info16->Release();
        _info16 = nullptr;
    }
    return hr;
}
