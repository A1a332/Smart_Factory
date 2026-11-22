// Copyright Monsue. All Rights Reserved.
#include "Remote_FactoryExitCrashBypass.h"

#include "Misc/CoreDelegates.h"          // FCoreDelegates::OnEnginePreExit
#include "UObject/UnrealType.h"          // TFieldIterator / FArrayProperty / FObjectProperty / FScriptArrayHelper
#include "UObject/UObjectIterator.h"     // TObjectIterator
#include "Remote_FactoryUpgrades.h"      // AWTUpgradeStorage / AWTUpgradeCloudDownloader 的 StaticClass
#include "Remote_FactoryLog.h"
#include "HAL/PlatformProcess.h"         // FPlatformProcess::GetDllHandle

// Windows: 拿本 DLL 的镜像基址与大小，用它识别"错位读出来的假 TArray.Data"。
#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include <psapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace
{
    bool bInstalled = false;

    /** 递归把一个对象的所有 UPROPERTY 引用/数组属性清成 null/空。用运行时 UClass 反射，天然对齐本体布局。 */
    void WT_ClearObjectReferences(UObject* Obj, int32 Depth)
    {
        if (!IsValid(Obj) || Depth > 2)
        {
            return;
        }

        UClass* Cls = Obj->GetClass();
        if (!Cls)
        {
            return;
        }

        for (TFieldIterator<FProperty> It(Cls, EFieldIteratorFlags::IncludeSuper); It; ++It)
        {
            FProperty* Prop = *It;
            if (!Prop)
            {
                continue;
            }

            if (FArrayProperty* Arr = CastField<FArrayProperty>(Prop))
            {
                void* Addr = Arr->ContainerPtrToValuePtr<void>(Obj);
                if (Addr)
                {
                    FScriptArrayHelper Helper(Arr, Addr);
                    Helper.EmptyValues();
                }
            }
            else if (FObjectProperty* ObjProp = CastField<FObjectProperty>(Prop))
            {
                ObjProp->SetObjectPropertyValue_InContainer(Obj, nullptr);
            }
            else if (FObjectPtrProperty* ObjPtrProp = CastField<FObjectPtrProperty>(Prop))
            {
                ObjPtrProp->SetObjectPtrPropertyValue_InContainer(Obj, TObjectPtr<UObject>());
            }
            else if (FInterfaceProperty* Iface = CastField<FInterfaceProperty>(Prop))
            {
                FScriptInterface Empty;
                Iface->SetPropertyValue_InContainer(Obj, Empty);
            }
        }
    }

#if PLATFORM_WINDOWS
    /**
     * 把对象内存里所有"指向本 DLL 镜像范围"的 8 字节值清零。
     *
     * 崩溃根因：本体 520140 析构 AFGBuildableStorage 时，按它的布局读
     * mCachedInputConnections.Data（普通 TArray，非 UPROPERTY）。旧 SDK 编译的 CDO
     * 在那块内存里存的是别的指针 —— 实测值落在 Remote_Factory.dll 镜像内
     * （bad=0x...BBE50000, base=0x...BBCC0000, delta=0x190000）。
     * 清掉这些假指针后，本体析构 Free(nullptr) 安全，不再崩。
     *
     * 合法性：退出瞬间 CDO 已无人使用；对象头(vtable/name/outer)指向 FactoryGame dll
     * 或堆，不在本 DLL 范围内，不会被误伤。
     */
    void WT_ZeroSelfModulePointers(UObject* Obj)
    {
        HMODULE Mod = ::GetModuleHandleW(TEXT("FactoryGameSteam-Remote_Factory-Win64-Shipping.dll"));
        if (!Mod)
        {
            return;
        }
        MODULEINFO Info = {};
        if (!::GetModuleInformation(::GetCurrentProcess(), Mod, &Info, sizeof(Info)) || !Info.SizeOfImage)
        {
            return;
        }

        const uintptr_t Lo = reinterpret_cast<uintptr_t>(Info.lpBaseOfDll);
        const uintptr_t Hi = Lo + Info.SizeOfImage;

        // 只扫 UObject 数据区（跳过头部 vtable/flags/name/outer，那些是合法的）。
        // 用 UClass 的反射 size 作上界，避免扫到对象外。
        UClass* Cls = Obj->GetClass();
        const int32 Size = Cls ? Cls->GetPropertiesSize() : 0;
        constexpr int32 SkipHeader = 64;   // UObject + UObjectBaseUtility 头部，保守跳过
        if (Size <= SkipHeader)
        {
            return;
        }

        int32 Zeroed = 0;
        uint8* Base = reinterpret_cast<uint8*>(Obj);
        for (int32 Off = SkipHeader; Off + 8 <= Size; Off += 8)
        {
            uintptr_t Val = 0;
            FMemory::Memcpy(&Val, Base + Off, sizeof(Val));
            if (Val >= Lo && Val < Hi)
            {
                FMemory::Memzero(Base + Off, sizeof(Val));
                ++Zeroed;
            }
        }
        if (Zeroed > 0)
        {
            UE_LOG(LogRemote_Factory, Log,
                TEXT("[wt-exit-bypass] zeroed %d self-module pointer(s) in %s"), Zeroed, *Obj->GetName());
        }
    }
#endif

    void WT_OnEnginePreExitBypass()
    {
        UE_LOG(LogRemote_Factory, Log, TEXT("[wt-exit-bypass] sanitizing upgrade CDOs before GC purge"));

        // 只处理我们自己的两个类，不碰任何他人的对象/类/CDO。
        UClass* Targets[] = {
            AWTUpgradeStorage::StaticClass(),
            AWTUpgradeCloudDownloader::StaticClass(),
        };

        int32 Cleared = 0;
        for (UClass* Cls : Targets)
        {
            if (!Cls)
            {
                continue;
            }
            UObject* CDO = Cls->GetDefaultObject(false);
            if (!IsValid(CDO))
            {
                continue;
            }
            WT_ClearObjectReferences(CDO, 0);
#if PLATFORM_WINDOWS
            WT_ZeroSelfModulePointers(CDO);
#endif
            ++Cleared;
        }

        UE_LOG(LogRemote_Factory, Log, TEXT("[wt-exit-bypass] sanitized %d CDO(s)"), Cleared);
    }
}

void WT_InstallExitCrashBypass()
{
    if (bInstalled)
    {
        return;
    }
    bInstalled = true;

    FCoreDelegates::OnEnginePreExit.AddStatic(&WT_OnEnginePreExitBypass);
    UE_LOG(LogRemote_Factory, Log, TEXT("[wt-exit-bypass] installed OnEnginePreExit hook"));
}
