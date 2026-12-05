#pragma once

// ===========================================================================
// 库存组件指针安全探针（ABI 错位 / 悬空指针防护）
//
// 背景：本 mod 用旧 SDK(502094) 编译，游戏本体 520140 的类布局不同。原版
// UFGInventoryComponent* 的 getter（GetStorageInventory/GetOutputInventory/
// GetFuelInventory...）全是 FORCEINLINE 裸读成员（FGBuildableStorage.h:30 等），
// 编译期偏移写死在 mod dll 里 —— 在 520140 本体对象上按旧偏移读，会读出一个
// UE5 FObjectHandle 编码值当裸指针（如 0x00000005000001c8 = index456/serial5）。
// 这种假指针非 null，普通 `if (!Inv)` 完全挡不住，直接传给 GetInventoryStacks()
// 就在引擎里 AV 崩游戏。历史上同类崩溃已发生多次，地址每次都不同。
//
// 修法：照搬 Remote_FactoryResearchTree.cpp 的 WT_RawNodeAlive SEH 探针 ——
// 野指针读本身就 AV，连 IsValidLowLevelFast（内部读 this->InternalIndex）也会
// 读野地址，所以必须把"读对象头"整体包进 __try，任何访问违例一律判死。
//
// __try 内不得有带析构的局部对象（C2712），本函数只做平凡操作、返回 int32。
// 返回码：1 = 活且类型正确；0 = 快速校验不过（null/野指针/非活对象）；
//         2 = 槽位已被别的对象复用（强校验不过）；3 = 类型不符；-1 = 访问违例。
// 只有 ==1 才允许解引用。
// ===========================================================================
#include <excpt.h>                       // GetExceptionCode / EXCEPTION_EXECUTE_HANDLER
#include "FGInventoryComponent.h"        // UFGInventoryComponent 完整类型（IsA / IsValidLowLevel）
#include "UObject/UnrealType.h"          // FindFProperty / FObjectProperty / FObjectPtrProperty
#include "Buildables/FGBuildableResourceExtractorBase.h"  // mExtractableResource / mExtractResourceNode 所在类
#include "Engine/EngineTypes.h"          // AActor 基础

// EXCEPTION_ACCESS_VIOLATION 定义在 winnt.h（excpt.h 不提供），直接写数值避免额外 include
// windows.h 带来的 min/max 宏污染。0xC0000005L = STATUS_ACCESS_VIOLATION。
#define WT_AV_CODE 0xC0000005L

static int32 WT_InvAlive(const UFGInventoryComponent* Inv)
{
    if (!Inv)
    {
        return 0;
    }
    __try
    {
        if (!Inv->IsValidLowLevelFast())
        {
            return 0;
        }
        if (!Inv->IsValidLowLevel())
        {
            return 2;
        }
        if (!Inv->IsA(UFGInventoryComponent::StaticClass()))
        {
            return 3;
        }
        return 1;
    }
    __except (GetExceptionCode() == WT_AV_CODE ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return -1;
    }
}

// ===========================================================================
// SEH 安全读类的包名（GetOutermost()->GetName/GetFName）
//
// 崩溃实证：B->GetClass()->GetOutermost()->GetName() 在 ABI 错位下，
// GetOutermost() 返回假 UPackage*（0x4262caac），随后 GetName()/FString::Contains
// 内联解引用崩。反复崩溃卡在同一条链。凡 UClass* 来源不可信（世界扫描的建筑类），
// 一律走这里：整个解引用链包进 SEH，任何 AV 判空串/空FName，绝不让游戏崩。
// 返回：0=拿到名字，非0=失败（AV/空类）。输出严格保持平凡类型以避开 C2712。
// ===========================================================================
// ★11-28 11:28 修 C2712：SEH(__try)不能出现在"有非平凡局部变量/引用参数"的函数里。
//   把 __try 抽到这个只传指针、只返回指针的平凡函数（OutSafeOuter 输出平凡指针）。
static int32 WT_SafeOuterPtr(const UClass* Cls, UObject*& OutSafeOuter)
{
    OutSafeOuter = nullptr;
    __try
    {
        UObject* Outer = Cls->GetOutermost();
        if (Outer && Outer->IsValidLowLevelFast()) { OutSafeOuter = Outer; }
    }
    __except (GetExceptionCode() == WT_AV_CODE ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return -1;
    }
    return 0;
}

static int32 WT_SafeOuterName(const UClass* Cls, FString& OutName)
{
    OutName.Empty();
    if (!Cls) { return 1; }
    UObject* SafeOuter = nullptr;
    const int32 SEHResult = WT_SafeOuterPtr(Cls, SafeOuter);
    if (SEHResult != 0) { return SEHResult; }
    if (!SafeOuter) { return 2; }
 // Outer 已通过 IsValidLowLevelFast，GetName 读自身头部字段安全（崩根在 GetOutermost）。
    OutName = SafeOuter->GetName();
    return 0;
}

// 日志专用：直接返回包名 FString（失败返回 "<unsafe>"），可安全 * 解引用
static FString WT_SafePkgForLog(const UClass* Cls)
{
    FString Name;
    WT_SafeOuterName(Cls, Name);
    return Name.IsEmpty() ? FString(TEXT("<unsafe>")) : Name;
}

// 同款但输出 FName（1557/1644 处用 GetFName）
static int32 WT_SafeOuterFName(const UClass* Cls, FName& OutName)
{
    OutName = NAME_None;
    if (!Cls) { return 1; }
    // ★11-28 11:29 同 C2712 修复：SEH 只走 WT_SafeOuterPtr（纯指针），FName 赋值放外面。
    UObject* SafeOuter = nullptr;
    const int32 SEHResult = WT_SafeOuterPtr(Cls, SafeOuter);
    if (SEHResult != 0) { OutName = NAME_None; return SEHResult; }
    if (!SafeOuter) { return 2; }
    OutName = SafeOuter->GetFName();
    return 0;
}

// ===========================================================================
// TSet 假指针崩溃根治：改用 TArray 线性查找（比较指针值，不进 TSet 哈希桶）
//
// 崩溃实证：PairedNodes.Contains(N)/CarrierSet.Contains(B) 的 TSet 内联比较
// 在 ABI 错位下解引用假指针 0x4262caac 崩（反复出现、地址固定）。TSet::Contains
// 内部按元素哈希分桶再比较，假元素会触发非法读。线性 TArray::Contains 只做
// 指针值 == 比较，不解引用、不哈希，天然免疫。元素个数最多几百，O(n) 无感。
// ===========================================================================
template<typename T, typename U>
static bool WT_LinContains(const TArray<T>& Arr, const U& Ptr)
{
    for (const T& E : Arr)
    {
        if (E == Ptr) { return true; }  // T/U 均为指针类型，== 只比值、不解引用
    }
    return false;
}

// ===========================================================================
// 通用 UObject 判活探针（SEH）—— 泛化自 WT_InvAlive。
// 用途：GetAllBuildablesRef()/TActorIterator 在旧 SDK + 520140 ABI 下可能返回
// 假指针（非 null，如 0x4262caac），if(!Ptr) 挡不住，进循环第一次 Ptr->GetClass()
// 就 AV。循环入口用它判活，一次覆盖整段 Ptr-> 解引用。
// 返回码同 WT_InvAlive：1=活；0/2/3/-1=各种死/坏，只有 ==1 可用。
// ===========================================================================
static int32 WT_UObjectAlive(const UObject* Obj)
{
    if (!Obj) { return 0; }
    __try
    {
        if (!Obj->IsValidLowLevelFast()) { return 0; }
        if (!Obj->IsValidLowLevel()) { return 2; }
        return 1;
    }
    __except (GetExceptionCode() == WT_AV_CODE ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return -1;
    }
}

// ===========================================================================
// 反射读采矿机所连资源节点（ABI 安全，替代 GetExtractableResource/GetResourceNode）
//
// 两个原版 getter 都是 FORCEINLINE 裸读成员（FGResourceNodeBase.h / 
// FGBuildableResourceExtractorBase.h:99/103）：旧 SDK 编译的偏移写死在 mod dll，
// 在 520140 本体对象上按旧偏移读 → 读出假的 TScriptInterface → 走接口 vtable
// GetInterfaceAddress 读 0x11 崩（实锤崩溃栈）。
//
// 正解：两个字段都是 UPROPERTY —— 反射按运行时 UClass 的属性偏移读，天然 ABI 安全：
//   mExtractableResource  : TObjectPtr<AActor>（:177，SaveGame/Replicated）
//   mExtractResourceNode  : TObjectPtr<AFGResourceNode>（:174，SaveGame，旧档兼容）
// 读出 AActor* 后由调用方用 Cast<AFGResourceNode>（对象类型判断，不碰接口 vtable）。
// 字段若为 FObjectProperty 或 FObjectPtrProperty 都兼容。
// ===========================================================================
static AActor* WT_ResolveExtractorResourceActor(const AFGBuildableResourceExtractorBase* Ex)
{
    if (!Ex || !IsValid(Ex))
    {
        return nullptr;
    }
    UClass* Cls = Ex->GetClass();
    static const TCHAR* FieldNames[] = { TEXT("mExtractableResource"), TEXT("mExtractResourceNode") };
    for (const TCHAR* Name : FieldNames)
    {
        if (FProperty* Prop = FindFProperty<FProperty>(Cls, Name))
        {
            AActor* Actor = nullptr;
            if (FObjectProperty* OP = CastField<FObjectProperty>(Prop))
            {
                Actor = Cast<AActor>(OP->GetObjectPropertyValue_InContainer(Ex));
            }
            else if (FObjectPtrProperty* OPP = CastField<FObjectPtrProperty>(Prop))
            {
                Actor = Cast<AActor>(OPP->GetObjectPtrPropertyValue_InContainer(Ex).Get());
            }
            if (IsValid(Actor))
            {
                return Actor;
            }
        }
    }
    return nullptr;
}
