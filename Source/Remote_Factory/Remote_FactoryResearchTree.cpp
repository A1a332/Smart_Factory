#include "Remote_FactoryResearchTree.h"

#include "Remote_FactoryLog.h"
#include "Remote_FactoryRegistry.h"          // WT_FEATURE_MAM_RESEARCH（研究树上架总闸）
#include "Remote_FactoryUpgradeResearch.h"   // EWTUpgradeTrack, 阶段/路线查询
#include "Remote_FactoryUpgradeRegistry.h"   // UWTUpgradePowerShardDescriptor（收回时连碎片一起扣）
#include "Remote_FactoryUpgrades.h"           // WT_RefreshResearchedUpgrades（研究完成即时刷新已放置升级建筑）
#include "FGResearchManager.h"
#include "AvailabilityDependencies/FGAvailabilityDependency.h"   // 探针：逐条依赖 AreDependenciesMet
#include "FGSchematicManager.h"   // 诊断：IsSchematicPurchased（T1 到底买了没）
#include "ItemAmount.h"           // 成本诊断：UFGSchematic::GetCost 返回 TArray<FItemAmount>
#include "Engine/World.h"         // AFGSchematicManager::Get(World) 需要完整类型
#include "FGPlayerController.h"   // LV16/LV17 提示：GetGameUI()->ShowTextNotification 给玩家弹一行提示
#include "UI/FGGameUI.h"         // UFGGameUI::ShowTextNotification(const FText&)
#include "FGCharacterPlayer.h"   // 12-05 补扣研究成本：取玩家背包
#include "FGInventoryComponent.h"// UFGInventoryComponent::Remove（SDK 空桩，必须 ProcessEvent）
#include "Kismet/GameplayStatics.h"          // 12-06 退款级联：GetAllActorsOfClass 枚举集装箱
#include "Buildables/FGBuildableStorage.h"   // 12-06 退款级联：GetStorageInventory（对应材料的集装箱）
#include "FGCentralStorageSubsystem.h"       // 12-06 退款级联：云端（位面存储）配额 mStoredItems
#include "FGItemPickup_Spawnable.h"          // 12-06 退款级联：SpawnInventoryCrate（脚下掉落箱）
#include "Containers/Ticker.h"   // 12-05：读档瞬间玩家可能未就绪，0.5s 重试补扣
#include "Engine/Engine.h"       // GEngine / FWorldContext（CDO 上 GetWorld() 为 null，必须绕道）
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"   // FindFProperty / FScriptArrayHelper（按名写节点属性）
#include "UObject/UObjectIterator.h" // TObjectIterator（按 mTechTier 扫原版里程碑，判 HUB 进度）
#include "Templates/Function.h"      // TFunction（研究记录元素 → Schematic 的统一读取器）
#include "Misc/FileHelper.h"         // 欠账落盘：SaveArrayToFile / LoadFileToArray
#include "Misc/Paths.h"              // FPaths::ProjectSavedDir（欠账文件目录）
#include "HAL/FileManager.h"         // MakeDirectory / Delete
#include "FGGameMode.h"              // AFGGameMode::GetSaveSessionName（欠账文件按存档绑定）
#include "FGSaveSession.h"           // UFGSaveSession::GetSaveIdentifier（存档唯一 ID，首选键）
#include <excpt.h>                // SEH：GetExceptionCode / EXCEPTION_ACCESS_VIOLATION（安全探测坏节点）

 // 定义在 Remote_FactoryUpgradeResearch.cpp：Apply 期原版里程碑类未注册齐时登记的门禁，
 // 由本文件的自愈 ticker 每轮补挂（幂等，挂完即零开销）。
void WT_EnsureMilestoneGates();

// ---------------------------------------------------------------------------
// Resolve the research node UClass once.
//
// UFGResearchTreeNode::GetNodeSchematic() is a non-virtual BlueprintImplementableEvent, so a
// plain C++ node instance returns null. The Blueprint Data asset "BP_WT_ResearchNode" (a child of
// UWTResearchTreeNode) implements GetNodeSchematic() to return its mNodeSchematic property, which
// C++ fills per-instance in ConfigureTree(). We therefore instantiate the BP class for every node.
// If the asset ever fails to cook/load we fall back to the native class (nodes then yield null
// schematics -- the tree still appears, but research is inert), so the game never crashes.
// ---------------------------------------------------------------------------
static UClass* GWTNodeClass = nullptr;
static bool    GWTNodeClassResolved = false;

static UClass* GetWTNodeClass()
{
    if (GWTNodeClassResolved)
    {
        return GWTNodeClass;
    }
    GWTNodeClassResolved = true;

 // 关键：原版**所有** MAM 节点共用一个蓝图数据资产 BPD_ResearchTreeNode
 // （ 从游戏 pak 解包实锤：FactoryGame/Content/FactoryGame/Schematics/Research/
 // BPD_ResearchTreeNode.uasset，11 棵原版树全部引用它）。它的蓝图变量是
 // Schematic(ClassProperty) / Coordinates(IntVector2D) / Parents / ChildrenAndRoads /
 // NodesToUnhide / UnhiddenBy，且 GetNodeSchematic() 返回 Schematic。
 // MAM 的图区就是靠 Coordinates 布局、Parents 连线的 —— 我们纯 C++ 节点这些字段一个都没有，
 // 所以"树在、节点在、图标在，图区一片空白"。而且 MAM 的 UMG 蓝图多半直接
 // Cast<BPD_ResearchTreeNode_C>，用自定义类会被 Cast 掉。**必须直接用原版那个类。**
 // (Fallback: 本项目自带的 BP -> 纯 C++ 类，保证任何情况下都不崩。)
    const TCHAR* Candidates[] = {
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTreeNode.BPD_ResearchTreeNode_C"),
 // 改名 Smart_Factory：新挂载根在最前，旧根保留兜底
        TEXT("/Smart_Factory/Research/BP_WT_ResearchNode.BP_WT_ResearchNode_C"),
        TEXT("/Game/Smart_Factory/Research/BP_WT_ResearchNode.BP_WT_ResearchNode_C"),
        TEXT("/Remote_Factory/Research/BP_WT_ResearchNode.BP_WT_ResearchNode_C"),
        TEXT("/Game/Remote_Factory/Research/BP_WT_ResearchNode.BP_WT_ResearchNode_C"),
 // fallback（铁律：改名后保留旧根兜底）
        TEXT("/WirelessTerminal/Research/BP_WT_ResearchNode.BP_WT_ResearchNode_C"),
        TEXT("/Game/WirelessTerminal/Research/BP_WT_ResearchNode.BP_WT_ResearchNode_C"),
        TEXT("BP_WT_ResearchNode_C"),
    };
    for (const TCHAR* Path : Candidates)
    {
        if (UClass* BP = LoadClass<UFGResearchTreeNode>(nullptr, Path))
        {
            BP->AddToRoot(); // : 静态裸 UClass* 不是 GC 引用，BP 类必须钉死
            GWTNodeClass = BP;

 // 取证：把该节点类的反射属性表打出来（一次进游戏就能核对名字/类型对不对）
            FString Props;
            for (TFieldIterator<FProperty> It(BP); It; ++It)
            {
                Props += FString::Printf(TEXT("%s(%s) "), *It->GetName(), *It->GetClass()->GetName());
            }
            WT_WARNF(TEXT("[wt-node] using node class '%s' props: %s"), *BP->GetName(), *Props);
            return GWTNodeClass;
        }
    }

    GWTNodeClass = UWTResearchTreeNode::StaticClass();
    WT_WARNF(TEXT("[research-tree] no BP node class found; falling back to native class "
                  "(tree visible but MAM graph will be blank)."));
    return GWTNodeClass;
}

// ---------------------------------------------------------------------------
// 按前缀在结构体作用域里找属性。
// 关键坑（ 实锤）：MAMTree_NodeData_Struct 是**蓝图自定义结构体（UserDefinedStruct）**，
// 其成员的运行时 FName 带 GUID 后缀（pak 名称表里的 `Schematic_27_3663...` 就是本名）——
// 按精确名 FindFProperty("Schematic") 对**原版节点也查不到**（[wt-nd] VANILLA ... prop missing 实锤）。
// 只能前缀匹配。
// ---------------------------------------------------------------------------
static FProperty* WT_FindStructMember(UStruct* Scope, const TCHAR* BaseName)
{
    for (TFieldIterator<FProperty> It(Scope); It; ++It)
    {
        if (It->GetName().StartsWith(BaseName))
        {
            return *It;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 12-05 三轮：研究记录数组的元素 → 其中的 Schematic 类。
//
// 两种元素结构都要兼容（FGResearchManager.h 一手）：
//   FResearchData（mCompletedResearch）
//       TSubclassOf<UFGSchematic> Schematic;            ← 直接成员
//   FResearchTime（mOngoingResearch / mSavedOngoingResearch）
//       FResearchData ResearchData;                     ← 嵌一层
//       float ResearchCompleteTimestamp;
//
// 早前两处都写死「元素里直接找 Schematic」，对 FResearchTime 恒找不到 ⇒
//   ① 正在倒计时（已付费）的研究被误判成"白送" ⇒ 收回 + 补扣材料；
//   ② 收回后 Purge 也删不掉记录 ⇒ 下一帧又变成"已付费" ⇒ 保留 ⇒ 来回抖动。
// 统一走本读取器，两处口径一致。
// ---------------------------------------------------------------------------
using FWTResearchSchematicReader = TFunction<UClass* (void* ElemPtr)>;

static FWTResearchSchematicReader WT_MakeResearchSchematicReader(FStructProperty* ElemSP)
{
    if (!ElemSP || !ElemSP->Struct)
    {
        return nullptr;
    }
    if (FClassProperty* CP = CastField<FClassProperty>(WT_FindStructMember(ElemSP->Struct, TEXT("Schematic"))))
    {
        return [CP](void* E) -> UClass* { return *CP->ContainerPtrToValuePtr<UClass*>(E); };
    }
    if (FStructProperty* DSP = CastField<FStructProperty>(WT_FindStructMember(ElemSP->Struct, TEXT("ResearchData"))))
    {
        if (FClassProperty* CP = CastField<FClassProperty>(WT_FindStructMember(DSP->Struct, TEXT("Schematic"))))
        {
            return [DSP, CP](void* E) -> UClass*
            {
                return *CP->ContainerPtrToValuePtr<UClass*>(DSP->ContainerPtrToValuePtr<void>(E));
            };
        }
    }
    return nullptr;
}

static int32 WT_RawNodeAlive(UFGResearchTreeNode* N);   // 前向声明（SEH 探针，定义见下方）

/** 原版 BP 节点的数据载体是 mNodeDataStruct 结构体；找不到就退回节点对象本身。 */
static void WT_GetNodeDataScope(UFGResearchTreeNode* Node, void*& OutData, UStruct*& OutScope)
{
 // 同型崩溃第三次根治（崩溃报告：UnrealType.h:695
 // `check(((UObject*)ContainerPtr)->IsValidLowLevel())`，栈顶 6 个 Remote_Factory 帧，
 // 上面紧挨 `AFGResearchManager::execIsTreeFullyResearched`，先打 "Other object in slot"）。
 //
 // 关键认知：下面 `NodeDataProp->ContainerPtrToValuePtr<void>(Node)` 走的是**UObject 容器重载**，
 // 它内部第一件事就是上面那条 `check()` —— 那是**断言、直接 Fatal 崩游戏，不是 AV**，
 // 所以既有 SEH 探针（WT_RawNodeAlive/WT_ProbeNodeSchematic）**根本拦不住它**
 // 先被 SEH 判活放行 → 再碰属性 → 撞断言带走进程。
 //
 // 故这里把强有效提为**前置条件**：不通过就让调用方拿到 null Data/Scope 并安全跳过，
 // 绝不再对可疑指针做任何属性访问。调用方必须判空（已在各点补齐）。
    OutData  = nullptr;
    OutScope = nullptr;
    if (!Node || WT_RawNodeAlive(Node) != 1)
    {
        return;
    }
    OutData  = Node;
    OutScope = Node->GetClass();
    if (FStructProperty* NodeDataProp = FindFProperty<FStructProperty>(Node->GetClass(), TEXT("mNodeDataStruct")))
    {
        OutData  = NodeDataProp->ContainerPtrToValuePtr<void>(Node);
        OutScope = NodeDataProp->Struct;
    }
}

// ===========================================================================
// 崩溃根治FTimerManager::Tick → 我们 mod 的 1s 定时器回调 →
// WT_TreeIsCorrupt / WT_FindLinkArray → N->IsValidLowLevelFast() 读 0x0000001000000120 AV）
//
// 根因：mNodes 与 WT_Blocks().Levels 里存的是**原始 UFGResearchTreeNode***。这些节点是世界内容，
// 地图重载/换图后其 UObject 被销毁，但裸指针仍留在数组里 ⇒ 悬空。当地址落在**未映射页**时，
// 连 IsValidLowLevelFast（内部读 this->InternalIndex）都会 AV —— 先前"UObject 内存走 free-list、
// 不会被 OS 回收，读 InternalIndex 不会 AV"的假设，在"分配器把整页归还 OS"时并不成立。
//
// 修法：把"解引用节点指针"整体包进 SEH。任何访问违例一律判"节点已死/不可读"，交由上层整树重建；
// 绝不让一次野指针读把整个游戏拖崩。与 WT_ProbeNodeSchematic 同款写法。
// __try 内不得有带析构的局部对象（C2712），故本函数只做平凡操作、返回 int32。
// 返回码：1 = 活且类型正确；0 = Fast 校验不过（野指针/非活对象）；2 = 强校验不过
// （槽位已被**别的**对象复用，即断言 IsValidLowLevel 的同一条判据）；3 = 类型不符；-1 = 访问违例。
// 追加强校验：Fast 只回答槽位里现在有没有活对象，**不保证就是原来那个**。
// 跨世界重进档 / 资产 CDO 被引擎重初始化后，旧节点指针的槽位会被本世界新建的同类型节点复用 ⇒
// Fast + IsA 双双通过，随后任何一次属性访问都撞 UnrealType.h:695 的 check() 直接崩（先打
// "Other object in slot"）。IsValidLowLevel() 会核对槽位里存的到底是不是 this——正是该断言的
// 同一条判据，而它自己只返回 bool、不 assert，所以可以安全地当作探针用。
// ===========================================================================
static int32 WT_RawNodeAlive(UFGResearchTreeNode* N)
{
    __try
    {
 // 第一关：引擎级快速校验（拦野地址、错对齐、vtable 无效、Class/Outer 非法）。
        if (!N->IsValidLowLevelFast())
        {
            return 0;
        }
 // 第二关：强校验 —— 槽位归属。拦指针已被复用成别的对象这种 Fast 放行的假活。
        if (!N->IsValidLowLevel())
        {
            return 2;
        }
 // 第三关：类型正确（防槽位被非节点 UObject 复用）。
        if (!N->IsA(UFGResearchTreeNode::StaticClass()))
        {
            return 3;
        }
 // 第四关（新 SDK 520140 必加）：对象已被 MarkAsGarbage/unreachable。
 // 槽位有效 + 类型正确都过得了，但 Blueprint 函数（GetNodeSchematic 等）的 ProcessEvent
 // 内部 `check(!IsUnreachable())` 是**断言不是 AV**，SEH 拦不住 ⇒ 直接 Fatal 崩进程
 // （崩溃栈：WT_ProbeNodeSchematic → GetNodeSchematic → ProcessEvent → check）。
 // IsUnreachable() 自身只返回 bool、不 assert，可安全当探针：判到就返回非 1，调用方跳过。
        if (N->IsUnreachable())
        {
            return 4;
        }
        return 1;
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return -1;
    }
}

// ===========================================================================
// MAM 连线修复 —— **树在、方块在、就是没有连线的真正根因**
//
// 实证链（全部来自游戏与本机 utoc，无一处猜测）
// ① 反射表实锤（ [wt-nd-prop]）
// Schematic(ClassProperty) / Coordinates(StructProperty) /
// Parents(ArrayProperty, inner=**StructProperty**) /
// ChildrenAndRoads(MapProperty, key=Struct, value=Struct) /
// UnhiddenBy(ArrayProperty, inner=Struct) / NodesToUnhide(ArrayProperty, inner=Struct)
// ② 起我们把 Parents 当对象引用数组写 ⇒ CastField<FObjectPropertyBase>(Inner)
// 恒为 null ⇒ 走not an object ref, skipped分支**静默跳过**。连续多版都在打
// [wt-node] member 'Parents' inner is StructProperty -- not an object ref, skipped.
// [wt-nd] WT[0] ... Parents=0 NodesToUnhide=0 UnhiddenBy=0 ← 一个都没写进去
// ③ 同一次 dump 的原版节点：Parents=1 / UnhiddenBy=4 ⇒ 原版是**有值**的，机制没错、写法错。
// ④ 社区权威说明（AniMouse《Understanding path drawing between Research Tree's nodes》）
// 基础连线走 Parents；ChildrenAndRoads 只是"更花哨的多检查点路径"的可选覆盖
// 实证吻合：原版 AOrganisms_2 / ACarapace_3 的 ChildrenAndRoads=0 但 Parents=1，照样连线。
// ⑤ 本机 utoc 资产名录实锤 MAM 图区的结构体家族：MAMTree_NodeData_Struct / MAMTree_RoadPoints /
// MAMTree_RoadStartEnd / MAMTree_RoadOccupiedTile / MAMTree_Vector2D_Array / Widget_MAMTree_Road
// ⇒ 图区里节点身份用 2D 坐标点这类小结构体表达，**不是对象指针**。
//
// 元素结构体是蓝图自定义结构体（UDS），成员 FName 带 GUID 后缀（如 X_12_3F2A…），
// 既不能硬编码、也不该猜名字。本版做法 = **活模板 + 身份字段覆盖**，全程反射
// ① 从一个**原版**节点的 Parents[0] 取一份"活模板"（字段名/类型/常量值全是真的）；
// ② 新元素先按字段 CopyCompleteValue 复制模板（保留颜色/标志/检查点等常量）；
// ③ 再覆盖身份字段：X/Y 数值（含嵌套点结构体 IntVector2D / FVector2D / MAMTree_RoadPoints）
// → 目标父节点坐标；模板里指向研究树节点的对象引用 → 指向目标父节点。
// 名字按**前缀**匹配（X_12_AB… → "X"），绕开 GUID 后缀。
// ④ 首次写入把元素结构体成员表 + 回读值打进；树建完再回读两条代表节点自证。
// —— 里的 [wt-link] 段落就是这次改动的验收依据。
// ===========================================================================

/** 一条连线目标：父节点 + 它的图区坐标（坐标才是 MAM 图区里节点的身份）。 */
struct FWTLinkTarget
{
    UFGResearchTreeNode* Node = nullptr;
    int32 X = 0;
    int32 Y = 0;
};

/** 读节点图区坐标（与写入走同一条反射路径）。 */
static bool WT_ReadNodeCoord(UFGResearchTreeNode* Node, int32& OutX, int32& OutY)
{
    if (!Node)
    {
        return false;
    }
    void*   Data  = nullptr;
    UStruct* Scope = nullptr;
    WT_GetNodeDataScope(Node, Data, Scope);
    if (!Data || !Scope)   // ：节点不可强信时一律拒（详见 WT_GetNodeDataScope 注释）
    {
        return false;
    }

    FStructProperty* CoordProp = CastField<FStructProperty>(WT_FindStructMember(Scope, TEXT("Coordinates")));
    if (!CoordProp)
    {
        return false;
    }
    void* CoordData = CoordProp->ContainerPtrToValuePtr<void>(Data);
    bool bAny = false;
    if (FIntProperty* XP = CastField<FIntProperty>(WT_FindStructMember(CoordProp->Struct, TEXT("X"))))
    {
        OutX = *XP->ContainerPtrToValuePtr<int32>(CoordData);
        bAny = true;
    }
    if (FIntProperty* YP = CastField<FIntProperty>(WT_FindStructMember(CoordProp->Struct, TEXT("Y"))))
    {
        OutY = *YP->ContainerPtrToValuePtr<int32>(CoordData);
        bAny = true;
    }
    return bAny;
}

static FWTLinkTarget WT_MakeLink(UFGResearchTreeNode* Node)
{
    FWTLinkTarget T;
    T.Node = Node;
    if (!WT_ReadNodeCoord(Node, T.X, T.Y))
    {
        T.X = 0;
        T.Y = 0;
    }
    return T;
}

/** 取节点数据里某个结构体数组成员（Parents / NodesToUnhide / UnhiddenBy 通用）。 */
static FArrayProperty* WT_FindLinkArray(UFGResearchTreeNode* Node, const TCHAR* MemberName, void*& OutData)
{
    OutData = nullptr;
 // 重载崩溃兜底：悬空/已释放节点（如跨地图残留的原版节点实例）判活失败即拒，
 // 绝不拿它去 WT_GetNodeDataScope 解引用（否则 Node->GetClass() 遍历坏属性链 → AV 0xfff）。
 // 再收紧：直接用 SEH 探针 WT_RawNodeAlive —— 悬空指针落在未映射页时，
 // 连 IsValidLowLevelFast 本身都会读野地址 AV，必须 SEH 兜住，否则定时器路径直接崩游戏。
    if (!Node || WT_RawNodeAlive(Node) != 1)
    {
        return nullptr;
    }
    void*   Data  = nullptr;
    UStruct* Scope = nullptr;
    WT_GetNodeDataScope(Node, Data, Scope);
    OutData = Data;
    if (!Data || !Scope)   // ：同上，拿不到有效作用域就当没这条链
    {
        return nullptr;
    }

    FArrayProperty* Arr = CastField<FArrayProperty>(WT_FindStructMember(Scope, MemberName));
    if (!Arr || !CastField<FStructProperty>(Arr->Inner))
    {
        return nullptr;
    }
    return Arr;
}

/** 属性值 → 可读文本（只用于一次性自证 dump，不进热路径）。 */
static FString WT_PropValueText(FProperty* Prop, void* Container, int32 Depth)
{
    if (!Prop || !Container)
    {
        return TEXT("<null>");
    }
    void* V = Prop->ContainerPtrToValuePtr<void>(Container);

    if (FObjectPropertyBase* OP = CastField<FObjectPropertyBase>(Prop))
    {
        UObject* O = OP->GetObjectPropertyValue(V);
        return O ? O->GetName() : TEXT("null");
    }
    if (FBoolProperty* BP = CastField<FBoolProperty>(Prop))
    {
        return BP->GetPropertyValue(V) ? TEXT("true") : TEXT("false");
    }
    if (FNumericProperty* NP = CastField<FNumericProperty>(Prop))
    {
        if (NP->IsInteger())
        {
            return FString::Printf(TEXT("%lld"), NP->GetSignedIntPropertyValue(V));
        }
        return FString::Printf(TEXT("%.3f"), NP->GetFloatingPointPropertyValue(V));
    }
    if (FStructProperty* SP = CastField<FStructProperty>(Prop))
    {
        if (Depth <= 0)
        {
            return FString::Printf(TEXT("{%s}"), *SP->Struct->GetName());
        }
        FString S(TEXT("{"));
        int32 n = 0;
        for (TFieldIterator<FProperty> It(SP->Struct); It && n < 8; ++It, ++n)
        {
            S += FString::Printf(TEXT("%s=%s "), *It->GetName(), *WT_PropValueText(*It, V, Depth - 1));
        }
        return S + TEXT("}");
    }
    if (FStrProperty* StrP = CastField<FStrProperty>(Prop))
    {
        return StrP->GetPropertyValue(V);
    }
    if (FNameProperty* NameP = CastField<FNameProperty>(Prop))
    {
        return NameP->GetPropertyValue(V).ToString();
    }
    if (FArrayProperty* AP = CastField<FArrayProperty>(Prop))
    {
        FScriptArrayHelper H(AP, V);
        return FString::Printf(TEXT("array[%d]"), H.Num());
    }
    if (FMapProperty* MP = CastField<FMapProperty>(Prop))
    {
        FScriptMapHelper H(MP, V);
        return FString::Printf(TEXT("map[%d]"), H.Num());
    }
    return Prop->GetClass()->GetName();
}

/** 结构体实例 → 可读文本。 */
static FString WT_StructValueText(UScriptStruct* S, void* Data, int32 Depth)
{
    if (!S || !Data)
    {
        return TEXT("<null>");
    }
    FString Out(TEXT("{"));
    int32 n = 0;
    for (TFieldIterator<FProperty> It(S); It && n < 12; ++It, ++n)
    {
        Out += FString::Printf(TEXT("%s(%s)=%s "), *It->GetName(), *It->GetClass()->GetName(),
                               *WT_PropValueText(*It, Data, Depth));
    }
    return Out + TEXT("}");
}

// ---------------------------------------------------------------------------
// 活模板：从原版节点取一份真实连线元素。
// 资产路径来自本机 utoc 目录索引实锤的 10 棵原版 MAM 树（BPD_ResearchTree_*）。
// ---------------------------------------------------------------------------
static UFGResearchTreeNode* GWT_LinkTplSrc   = nullptr;   // 模板所在的原版节点（**仅本世界有效**）
static UClass*              GWT_LinkTplTree  = nullptr;   // 它所在的树（schema dump 用）
static bool                 GWT_LinkTplTried = false;

/**
 * 第二次换档崩溃根治（BuildResearchTrees 内 Assert IsValidLowLevel @ UnrealType.h:695）
 *
 * 现象：同一进程内第二次加载存档（换档/重进）时，崩在
 * `[wt-trace] > World.BuildResearchTrees` 之后，先打 `LogUObjectArray: Warning: Other object in slot`
 * 再断言 `((UObject*)ContainerPtr)->IsValidLowLevel()`，且调用栈里有一串 Remote_Factory 帧。
 *
 * 根因（**上一轮 11-07 的修复不够**）：
 * 上一轮把守卫写成 `IsValidLowLevelFast() && IsA(UFGResearchTreeNode::StaticClass())`，以为能拦住悬空。
 * 但 `IsValidLowLevelFast()` 只回答这个槽位里**现在**有没有一个活对象，**它不保证该对象就是原来那个**。
 * 跨世界时：旧世界的原版节点被销毁 → 槽位被**本世界新建的同类型节点**（同样是 BPD_ResearchTreeNode_C）
 * 复用 → 两道检查**全部通过** → 继续用这个已指向别人的旧指针当模板去读 Parents 数组
 * → 属性容器指针与对象不匹配 → 断言 IsValidLowLevel() 失败（`Other object in slot` 正是此意）。
 * ⇒ 判活 + 判类型不足以识别跨世界复用，**UObject 实例一律不可跨世界缓存**（项目铁律再次应验）。
 *
 * 本版修法：**不跨世界缓存节点实例**。
 * `WT_ResetLinkTemplateCache()` 在每次 `WT_BuildResearchTrees()`（每个世界 CONSTRUCTION 都会跑）
 * 开头强制清空缓存，于是模板永远在**当前世界**重新获取一次。
 * 建树本身每个世界只跑一次，重取成本可忽略；而 `GWT_LinkTplTree`（UClass）跨世界安全，保留不清。
 */
static void WT_ResetLinkTemplateCache()
{
    GWT_LinkTplSrc   = nullptr;   // 旧世界节点实例，世界一换即悬空，绝不能留
    GWT_LinkTplTried = false;     // 允许本世界重新获取
}

static void WT_AcquireLinkTemplate()
{
 // 缓存只在本世界已经成功取过、且指针仍是本世界那个节点时才复用。
 // 注意顺序：这里**不再**用 IsValidLowLevelFast 作为唯一凭据（它对槽位复用会误判），
 // 而是依赖 WT_ResetLinkTemplateCache() 在每个世界开头强制失效 —— 二者配合才安全。
    if (GWT_LinkTplTried && GWT_LinkTplSrc)
    {
        return;
    }
    GWT_LinkTplTried = true;
    GWT_LinkTplSrc   = nullptr;   // 取失败也保持 null，走默认元素路径（不崩）

    static const TCHAR* kVanillaTreePaths[] = {
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_AlienOrganisms.BPD_ResearchTree_AlienOrganisms_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_AlienTech.BPD_ResearchTree_AlienTech_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_Caterium.BPD_ResearchTree_Caterium_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_HardDrive.BPD_ResearchTree_HardDrive_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_Mycelia.BPD_ResearchTree_Mycelia_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_Nutrients.BPD_ResearchTree_Nutrients_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_PowerSlugs.BPD_ResearchTree_PowerSlugs_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_Quartz.BPD_ResearchTree_Quartz_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_Sulfur.BPD_ResearchTree_Sulfur_C"),
        TEXT("/Game/FactoryGame/Schematics/Research/BPD_ResearchTree_XMas.BPD_ResearchTree_XMas_C"),
    };

 // 两遍选择
 // ① 优先挑真有 ChildrenAndRoads 连线的节点 —— WT_AddChildRoad 需要它的连线形状当模板；
 // ② 退而求其次挑有 Parents的节点 —— WT_AppendLinkElem 只需要成员类型匹配，空条目也能用。
 // 任一遍命中即返回；两遍都空才走默认构造路径（不崩）。
    auto NodeHasRoad = [](UFGResearchTreeNode* N) -> bool
    {
        void* ND = nullptr; UStruct* NS = nullptr;
        WT_GetNodeDataScope(N, ND, NS);
        if (!ND || !NS)   // ：不可强信的节点（跨世界残留等）直接判无连线
        {
            return false;
        }
        if (FMapProperty* CMap = CastField<FMapProperty>(WT_FindStructMember(NS, TEXT("ChildrenAndRoads"))))
        {
            FScriptMapHelper CH(CMap, CMap->ContainerPtrToValuePtr<void>(ND));
            return CH.Num() > 0;
        }
        return false;
    };

 // 第一遍：ChildrenAndRoads 条目（连线形状模板）
    for (const TCHAR* Path : kVanillaTreePaths)
    {
        UClass* TreeCls = LoadClass<UFGResearchTree>(nullptr, Path);
        if (!TreeCls)
        {
            continue;
        }
        TArray<UFGResearchTreeNode*> Nodes = UFGResearchTree::GetNodes(TreeCls);
        for (UFGResearchTreeNode* N : Nodes)
        {
            if (NodeHasRoad(N))
            {
                GWT_LinkTplSrc  = N;
                GWT_LinkTplTree = TreeCls;
                WT_WARNF(TEXT("[wt-link] road template acquired from vanilla node '%s' (ChildrenAndRoads[0])."), *N->GetName());
                return;
            }
        }
    }
 // 第二遍：Parents 条目兜底
    for (const TCHAR* Path : kVanillaTreePaths)
    {
        UClass* TreeCls = LoadClass<UFGResearchTree>(nullptr, Path);
        if (!TreeCls)
        {
            continue;
        }
        TArray<UFGResearchTreeNode*> Nodes = UFGResearchTree::GetNodes(TreeCls);
        for (UFGResearchTreeNode* N : Nodes)
        {
            void* D = nullptr;
            FArrayProperty* Arr = WT_FindLinkArray(N, TEXT("Parents"), D);
            if (!Arr)
            {
                continue;
            }
            FScriptArrayHelper H(Arr, Arr->ContainerPtrToValuePtr<void>(D));
            if (H.Num() <= 0)
            {
                continue;
            }
            GWT_LinkTplSrc  = N;
            GWT_LinkTplTree = TreeCls;
            WT_WARNF(TEXT("[wt-link] element template acquired from vanilla node '%s' (Parents[0])."), *N->GetName());
            return;
        }
    }
    WT_WARNF(TEXT("[wt-link] no vanilla Parents/ChildrenAndRoads element found; writing default-constructed link elements."));
}

/**
 * 覆盖元素里的身份字段：X/Y 数值 + 指向研究树节点的对象引用。
 * 返回写进去的字段数（0 = 没认出身份字段 —— 会告警，[wt-link] dump 会给出真实成员表）。
 */
static int32 WT_WriteLinkIdentity(UScriptStruct* S, uint8* Elem, const uint8* Src, const FWTLinkTarget& T, int32 Depth)
{
    int32 Written = 0;

    for (TFieldIterator<FProperty> It(S); It; ++It)
    {
        FProperty* P  = *It;
        void*      D  = P->ContainerPtrToValuePtr<void>(Elem);
        void*      Sv = Src ? P->ContainerPtrToValuePtr<void>(const_cast<uint8*>(Src)) : nullptr;
        const FString Name = P->GetName();

        if (FObjectPropertyBase* OP = CastField<FObjectPropertyBase>(P))
        {
 // 身份判定：模板里这个字段指向一个研究树节点（没有模板时看字段声明的类）
            bool bIdentity = false;
            if (Sv)
            {
                UObject* Cur = OP->GetObjectPropertyValue(Sv);
                bIdentity = Cur && Cur->IsA(UFGResearchTreeNode::StaticClass());
            }
            else if (OP->PropertyClass)
            {
                bIdentity = OP->PropertyClass->IsChildOf(UFGResearchTreeNode::StaticClass());
            }
            if (bIdentity && T.Node)
            {
                OP->SetObjectPropertyValue(D, T.Node);
                ++Written;
            }
            continue;
        }

        if (FStructProperty* SP = CastField<FStructProperty>(P))
        {
 // 坐标点 / 嵌套包装结构体（IntVector2D / FVector2D / MAMTree_RoadPoints…）
            Written += WT_WriteLinkIdentity(SP->Struct, static_cast<uint8*>(D),
                                            Sv ? static_cast<const uint8*>(Sv) : nullptr, T, Depth + 1);
            continue;
        }

        if (FNumericProperty* NP = CastField<FNumericProperty>(P))
        {
            const bool bX = Name.StartsWith(TEXT("X"));
            const bool bY = Name.StartsWith(TEXT("Y"));
            if (bX || bY)
            {
                const int32 Val = bX ? T.X : T.Y;
                if (NP->IsInteger())
                {
                    NP->SetIntPropertyValue(D, static_cast<int64>(Val));
                }
                else
                {
                    NP->SetFloatingPointPropertyValue(D, static_cast<double>(Val));
                }
                ++Written;
            }
            continue;
        }
    }

 // 兜底：整份结构体一个身份字段都没认出来，但有数值成员 ⇒ 按声明顺序当 (X, Y)。
    if (Depth == 0 && Written == 0)
    {
        int32 k = 0;
        for (TFieldIterator<FProperty> It(S); It; ++It)
        {
            FNumericProperty* NP = CastField<FNumericProperty>(*It);
            if (!NP)
            {
                continue;
            }
            void* D = NP->ContainerPtrToValuePtr<void>(Elem);
            const int32 Val = (k == 0) ? T.X : T.Y;
            if (NP->IsInteger())
            {
                NP->SetIntPropertyValue(D, static_cast<int64>(Val));
            }
            else
            {
                NP->SetFloatingPointPropertyValue(D, static_cast<double>(Val));
            }
            ++k;
            ++Written;
            if (k >= 2)
            {
                break;
            }
        }
        if (Written > 0)
        {
            WT_WARNF(TEXT("[wt-link] element '%s' has no X/Y-named numeric; wrote %d positional as (X=%d, Y=%d)."),
                     *S->GetName(), Written, T.X, T.Y);
        }
    }
    return Written;
}

/** 读一个连线元素（IntVector2D 形状）的 X/Y；成功返回 true。用于去重比对。 */
static bool WT_TryReadElemCoords(UScriptStruct* S, const uint8* Elem, int32& OutX, int32& OutY)
{
    if (!S || !Elem)
    {
        return false;
    }
    bool bGotX = false, bGotY = false;
    for (TFieldIterator<FProperty> It(S); It; ++It)
    {
        FNumericProperty* NP = CastField<FNumericProperty>(*It);
        if (!NP || !NP->IsInteger())
        {
            continue;
        }
        const FString Name = It->GetName();
        const void* V = It->ContainerPtrToValuePtr<void>(const_cast<uint8*>(Elem));
        if (Name.StartsWith(TEXT("X"))) { OutX = static_cast<int32>(NP->GetSignedIntPropertyValue(V)); bGotX = true; }
        else if (Name.StartsWith(TEXT("Y"))) { OutY = static_cast<int32>(NP->GetSignedIntPropertyValue(V)); bGotY = true; }
    }
    return bGotX && bGotY;
}

/** 往 Parents / NodesToUnhide / UnhiddenBy 追加一条连线（元素 = 蓝图结构体，全程反射）。 */
static int32 WT_AppendLinkElem(UFGResearchTreeNode* Node, const TCHAR* MemberName, const FWTLinkTarget& T)
{
    if (!Node || !T.Node)
    {
        return 0;
    }
    WT_AcquireLinkTemplate();

    void* D = nullptr;
    FArrayProperty* Arr = WT_FindLinkArray(Node, MemberName, D);
    if (!Arr)
    {
        static TSet<FName> Warned;
        const FName Key(MemberName);
        if (!Warned.Contains(Key))
        {
            Warned.Add(Key);
            WT_WARNF(TEXT("[wt-link] member '%s' is not a struct array on node data -- 连线跳过（不崩）。"), MemberName);
        }
        return 0;
    }

    UScriptStruct* S = CastField<FStructProperty>(Arr->Inner)->Struct;

 // 活模板：同一个成员 + 同一个结构体类型才可用（Parents 与 UnhiddenBy 结构体不一定相同）
    const uint8* Src = nullptr;
    if (GWT_LinkTplSrc)
    {
        void* TD = nullptr;
        FArrayProperty* TArr = WT_FindLinkArray(GWT_LinkTplSrc, MemberName, TD);
        if (TArr && CastField<FStructProperty>(TArr->Inner)->Struct == S)
        {
            FScriptArrayHelper TH(TArr, TArr->ContainerPtrToValuePtr<void>(TD));
            if (TH.Num() > 0)
            {
                Src = static_cast<const uint8*>(TH.GetRawPtr(0));
            }
        }
    }

    FScriptArrayHelper H(Arr, Arr->ContainerPtrToValuePtr<void>(D));

 // 去重（连线不显示的真正原因之一）
 // 曾出现 `Parents=2 pts=(1,0)(1,0)` —— 同一父坐标写了两条。原版 Parents 从不重复，
 // MAM 按坐标索引连线，重复项会命中同一条而被判无效/互相覆盖 ⇒ 画不出线。
 // 这里写入前先扫已有元素：若已存在同坐标条目就直接返回（不再追加）。
    for (int32 i = 0; i < H.Num(); ++i)
    {
        const uint8* Ex = static_cast<const uint8*>(H.GetRawPtr(i));
        int32 ExX = 0, ExY = 0;
        if (WT_TryReadElemCoords(S, Ex, ExX, ExY) && ExX == T.X && ExY == T.Y)
        {
            return 0;   // 已有同坐标连线，跳过（幂等）
        }
    }

    const int32 Idx = H.AddValue();                       // 默认构造（对象引用置空）
    uint8* Dst = static_cast<uint8*>(H.GetRawPtr(Idx));

    if (Src)
    {
        for (TFieldIterator<FProperty> It(S); It; ++It)   // 先抄模板常量，再覆盖身份
        {
            It->CopyCompleteValue_InContainer(Dst, const_cast<uint8*>(Src));
        }
    }
    const int32 Written = WT_WriteLinkIdentity(S, Dst, Src, T, 0);

    static bool bDumpOnce = false;
    if (!bDumpOnce)
    {
        bDumpOnce = true;
        FString Members;
        for (TFieldIterator<FProperty> It(S); It; ++It)
        {
            Members += FString::Printf(TEXT("%s(%s) "), *It->GetName(), *It->GetClass()->GetName());
        }
        WT_WARNF(TEXT("[wt-link] elemStruct=%s members: %s"), *S->GetName(), *Members);
        WT_WARNF(TEXT("[wt-link] first write member=%s template=%s wroteFields=%d target=%s(%d,%d) readback=%s"),
                 MemberName, Src ? TEXT("yes") : TEXT("no"), Written,
                 *T.Node->GetName(), T.X, T.Y, *WT_StructValueText(S, Dst, 1));
    }
    return Written;
}

/**
 * 一次性留档：原版 ChildrenAndRoads（Map<结构体,结构体>）的真实成员表。
 * 本版不写它（原版节点普遍为 0 也照样连线）；它代表"多检查点的弯曲路径"，
 * 先把布局抓进，万一将来要画弯线就不必再进一次游戏取证。
 */
static void WT_DumpVanillaRoadSchemaOnce()
{
    static bool bDone = false;
    if (bDone || !GWT_LinkTplTree)
    {
        return;
    }
    bDone = true;

    TArray<UFGResearchTreeNode*> Nodes = UFGResearchTree::GetNodes(GWT_LinkTplTree);
    for (UFGResearchTreeNode* N : Nodes)
    {
        void*   D     = nullptr;
        UStruct* Scope = nullptr;
        WT_GetNodeDataScope(N, D, Scope);
        if (!D || !Scope)   // ：不可强信的节点跳过
        {
            continue;
        }
        FMapProperty* MP = CastField<FMapProperty>(WT_FindStructMember(Scope, TEXT("ChildrenAndRoads")));
        if (!MP)
        {
            continue;
        }
        FScriptMapHelper H(MP, MP->ContainerPtrToValuePtr<void>(D));
        if (H.Num() <= 0)
        {
            continue;
        }
        FStructProperty* KP = CastField<FStructProperty>(MP->KeyProp);
        FStructProperty* VP = CastField<FStructProperty>(MP->ValueProp);
        WT_WARNF(TEXT("[wt-road] node '%s' ChildrenAndRoads=%d keyStruct=%s valueStruct=%s"),
                 *N->GetName(), H.Num(),
                 KP ? *KP->Struct->GetName() : TEXT("<not a struct>"),
                 VP ? *VP->Struct->GetName() : TEXT("<not a struct>"));
        if (KP)
        {
            WT_WARNF(TEXT("[wt-road]   key   %s"), *WT_StructValueText(KP->Struct, H.GetKeyPtr(0), 1));
        }
        if (VP)
        {
            WT_WARNF(TEXT("[wt-road]   value %s"), *WT_StructValueText(VP->Struct, H.GetValuePtr(0), 1));
        }
        return;
    }
    WT_WARNF(TEXT("[wt-road] no vanilla ChildrenAndRoads entry found for schema dump."));
}

// ---------------------------------------------------------------------------
// 连线诊断：把原版有连线节点与我们的父→子节点对逐字段打印成文本，
// 用于对照到底哪个字段驱动连线、以及我们写的值是否正确。前缀 [wt-cmp]，一次性输出。
// ---------------------------------------------------------------------------
static UFGResearchTreeNode* WT_FindLevelNode(int32 Track, int32 Stage, int32 Level);   // 前向声明

static void WT_DumpNodeLinks(UFGResearchTreeNode* N, const FString& Tag)
{
    if (!N)
    {
        WT_WARNF(TEXT("[wt-cmp] %s = null"), *Tag);
        return;
    }
    void* D = nullptr; UStruct* Scope = nullptr;
    WT_GetNodeDataScope(N, D, Scope);
    if (!D || !Scope) { WT_WARNF(TEXT("[wt-cmp] %s = no scope"), *Tag); return; }

    auto FieldStructText = [&](const TCHAR* M, int32 Depth) -> FString
    {
        if (FProperty* P = WT_FindStructMember(Scope, M))
            if (FStructProperty* SP = CastField<FStructProperty>(P))
                return WT_StructValueText(SP->Struct, SP->ContainerPtrToValuePtr<void>(D), Depth);
        return TEXT("<none>");
    };
    auto DumpArr = [&](const TCHAR* M) -> FString
    {
        if (FArrayProperty* A = CastField<FArrayProperty>(WT_FindStructMember(Scope, M)))
        {
            FScriptArrayHelper H(A, A->ContainerPtrToValuePtr<void>(D));
            UScriptStruct* ES = CastField<FStructProperty>(A->Inner)->Struct;
            FString S = FString::Printf(TEXT("%s[%d]"), M, H.Num());
            for (int32 i = 0; i < H.Num() && i < 3; ++i)
                S += FString::Printf(TEXT("  [%d]=%s"), i, *WT_StructValueText(ES, H.GetRawPtr(i), 3));
            return S;
        }
        return FString::Printf(TEXT("%s=<missing>"), M);
    };
    auto DumpMap = [&](const TCHAR* M) -> FString
    {
        if (FMapProperty* MP = CastField<FMapProperty>(WT_FindStructMember(Scope, M)))
        {
            FScriptMapHelper H(MP, MP->ContainerPtrToValuePtr<void>(D));
            FString S = FString::Printf(TEXT("%s[%d]"), M, H.Num());
            const int32 NE = FMath::Min<int32>(H.Num(), 3);
            for (int32 e = 0; e < NE; ++e)
            {
                S += FString::Printf(TEXT("  key%d=%s"), e,
                                     *WT_StructValueText(CastField<FStructProperty>(MP->KeyProp)->Struct, H.GetKeyPtr(e), 2));
                uint8* VPtr = static_cast<uint8*>(H.GetValuePtr(e));
                S += TEXT(" pts=");
                if (FStructProperty* VP = CastField<FStructProperty>(MP->ValueProp))
                {
                    if (FArrayProperty* PtsArr = CastField<FArrayProperty>(WT_FindStructMember(VP->Struct, TEXT("Points"))))
                    {
                        FScriptArrayHelper PA(PtsArr, PtsArr->ContainerPtrToValuePtr<void>(VPtr));
                        S += FString::Printf(TEXT("array[%d]"), PA.Num());
                        UScriptStruct* PES = CastField<FStructProperty>(PtsArr->Inner)->Struct;
                        for (int32 i = 0; i < PA.Num() && i < 6; ++i)
                        {
                            int32 px = 0, py = 0;
                            if (WT_TryReadElemCoords(PES, static_cast<const uint8*>(PA.GetRawPtr(i)), px, py))
                                S += FString::Printf(TEXT(" p%d=(%d,%d)"), i, px, py);
                        }
                    }
                }
            }
            return S;
        }
        return FString::Printf(TEXT("%s=<missing>"), M);
    };

    WT_WARNF(TEXT("[wt-cmp] %s  Coords=%s"), *Tag, *FieldStructText(TEXT("Coordinates"), 3));
    WT_WARNF(TEXT("[wt-cmp]   %s"), *DumpArr(TEXT("Parents")));
    WT_WARNF(TEXT("[wt-cmp]   %s"), *DumpMap(TEXT("ChildrenAndRoads")));
    WT_WARNF(TEXT("[wt-cmp]   %s"), *DumpArr(TEXT("UnhiddenBy")));
    WT_WARNF(TEXT("[wt-cmp]   %s"), *DumpArr(TEXT("NodesToUnhide")));
}

static void WT_DumpConnectionComparisonOnce()
{
    static bool bDone = false;
    if (bDone) return;
    bDone = true;

 // 原版：找一个真有 Parents 的节点（即原版里会画连线的节点），看它 Parents 元素长啥样
    if (GWT_LinkTplTree)
    {
        TArray<UFGResearchTreeNode*> VNodes = UFGResearchTree::GetNodes(GWT_LinkTplTree);
        for (UFGResearchTreeNode* VN : VNodes)
        {
            void* VD = nullptr; UStruct* VS = nullptr;
            WT_GetNodeDataScope(VN, VD, VS);
            if (!VD || !VS)   // ：不可强信的节点跳过
            {
                continue;
            }
            if (FArrayProperty* A = CastField<FArrayProperty>(WT_FindStructMember(VS, TEXT("Parents"))))
            {
                FScriptArrayHelper H(A, A->ContainerPtrToValuePtr<void>(VD));
                if (H.Num() > 0) { WT_DumpNodeLinks(VN, TEXT("VANILLA(hasParents)")); break; }
            }
        }
    }
 // 我们的：阶段1 LV4（父）→ 阶段2 LV1（子），抽一条轨道对照
    if (UFGResearchTreeNode* From = WT_FindLevelNode(0, 1, 4))
        WT_DumpNodeLinks(From, TEXT("OUR-t0-S1LV4(parent)"));
    if (UFGResearchTreeNode* To = WT_FindLevelNode(0, 2, 1))
        WT_DumpNodeLinks(To, TEXT("OUR-t0-S2LV1(child)"));
}

/**
 * 同一个方块买 4 次的核心：A 研究完成后揭示 B。
 * A.NodesToUnhide += B 的坐标；B.UnhiddenBy += A 的坐标。两个方向都写，MAM 读哪个都不会空。
 *
 * 调用约束（ 血泪）：**必须等 To 的坐标已经写完再调用**。
 * 元素是 IntVector2D 格点，`WT_MakeLink(To)` 是"立刻读当前坐标"的快照语义；
 * 在 WT_WriteNodeData(To, ...) 之前调用会拿到默认 (0,0)，：
 * `[wt-nd] WT[0] ... Coords=(1,0) ... NodesToUnhide=1 pts=(0,0)`
 * 而图是按坐标索引的 ⇒ 等于凭空遮住 (0,0) 那个节点。
 */
static void WT_LinkUnhide(UFGResearchTreeNode* From, UFGResearchTreeNode* To)
{
    if (!From || !To)
    {
        return;
    }
    WT_AppendLinkElem(From, TEXT("NodesToUnhide"), WT_MakeLink(To));
    WT_AppendLinkElem(To,   TEXT("UnhiddenBy"),    WT_MakeLink(From));
}

// ---------------------------------------------------------------------------
// **MAM 连线**：原版画线读**父节点**的 `ChildrenAndRoads`
// （Map<子坐标 IntVector2D, MAMTree_RoadPoints{ Points:Array<坐标> }>）。只写 Parents 不够
// （Parents 只表从属/前置），必须给父节点写 ChildrenAndRoads 才会出线。
// 做法：用活模板整体拷贝原版节点的 ChildrenAndRoads 条目（key+value），再把 key 坐标与
// value 的 Points[0] 坐标覆写成子节点坐标 —— 与原版直线段同形。模板取自 GWT_LinkTplSrc
// （dump 实锤其 ChildrenAndRoads=1，如 AOrganisms_3）。
// ---------------------------------------------------------------------------

/** 在结构体（含数组）里深度优先找第一个坐标结构(IntVector2D/FVector2D) 并写入 X/Y，命中即止。 */
static bool WT_SetFirstCoordInStruct(UScriptStruct* S, uint8* Elem, const FWTLinkTarget& T)
{
    for (TFieldIterator<FProperty> It(S); It; ++It)
    {
        FProperty* P = *It;
        void*      D = P->ContainerPtrToValuePtr<void>(Elem);
        if (FStructProperty* SP = CastField<FStructProperty>(P))
        {
            if (WT_WriteLinkIdentity(SP->Struct, static_cast<uint8*>(D), nullptr, T, 0) > 0)
            {
                return true;
            }
            if (WT_SetFirstCoordInStruct(SP->Struct, static_cast<uint8*>(D), T))
            {
                return true;
            }
        }
        else if (FArrayProperty* AP = CastField<FArrayProperty>(P))
        {
            if (FStructProperty* IStr = CastField<FStructProperty>(AP->Inner))
            {
                FScriptArrayHelper AH(AP, D);
                if (AH.Num() > 0)
                {
                    uint8* E0 = static_cast<uint8*>(AH.GetRawPtr(0));
                    if (WT_WriteLinkIdentity(IStr->Struct, E0, nullptr, T, 0) > 0)
                    {
                        return true;
                    }
                    if (WT_SetFirstCoordInStruct(IStr->Struct, E0, T))
                    {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

/** 给父节点写一条 ChildrenAndRoads 入口（key=子坐标，value=路径点[子坐标]），让 MAM 画出连线。 */
static void WT_AddChildRoad(UFGResearchTreeNode* Parent, const FWTLinkTarget& Child)
{
    if (!Parent || !Child.Node)
    {
        return;
    }
    void*   D     = nullptr;
    UStruct* Scope = nullptr;
    WT_GetNodeDataScope(Parent, D, Scope);
    if (!D || !Scope)   // ：父节点不可强信（跨世界残留等）→ 不写连线，避免碰属性撞断言
    {
        return;
    }
    FMapProperty* MP = CastField<FMapProperty>(WT_FindStructMember(Scope, TEXT("ChildrenAndRoads")));
    if (!MP)
    {
        return;
    }
    UScriptStruct* KeyStruct = CastField<FStructProperty>(MP->KeyProp)->Struct;
    UScriptStruct* ValStruct = CastField<FStructProperty>(MP->ValueProp)->Struct;

 // 确保本世界模板已就绪（幂等，重复使用安全）
    WT_AcquireLinkTemplate();

 // 模板：原版节点 ChildrenAndRoads[0] 的 key+value（整体拷贝，避免猜 Points 元素类型）
    uint8* KeyProto = nullptr;
    uint8* ValProto = nullptr;
    if (GWT_LinkTplSrc)
    {
        void* TD = nullptr; UStruct* TS = nullptr;
        WT_GetNodeDataScope(GWT_LinkTplSrc, TD, TS);
        if (TD && TS)   // ：模板源跨世界残留时 TS 为空，直接跳过取模板
        {
            if (FMapProperty* TMP = CastField<FMapProperty>(WT_FindStructMember(TS, TEXT("ChildrenAndRoads"))))
            {
                FScriptMapHelper TH(TMP, TMP->ContainerPtrToValuePtr<void>(TD));
                if (TH.Num() > 0)
                {
                    KeyProto = static_cast<uint8*>(TH.GetKeyPtr(0));
                    ValProto = static_cast<uint8*>(TH.GetValuePtr(0));
                }
            }
        }
    }

    FScriptMapHelper H(MP, MP->ContainerPtrToValuePtr<void>(D));
 // 正确 API：FScriptMapHelper::AddDefaultValue_Invalid_NeedsRehash() 返回新条目索引 int32；
 // 加完条目后必须 Rehash() 才成有效 map（见 UnrealType.h 注释）。
    const int32 Idx = H.AddDefaultValue_Invalid_NeedsRehash();
    uint8* K = static_cast<uint8*>(H.GetKeyPtr(Idx));
    uint8* V = static_cast<uint8*>(H.GetValuePtr(Idx));
    if (KeyProto) KeyStruct->CopyScriptStruct(K, KeyProto); else KeyStruct->InitializeStruct(K);
    if (ValProto) ValStruct->CopyScriptStruct(V, ValProto); else ValStruct->InitializeStruct(V);

 // 覆写 key = 子坐标（直接写顶层 X/Y）
    WT_WriteLinkIdentity(KeyStruct, K, KeyProto, Child, 0);

 // 父节点坐标（构造正交拐点用）。MAM 图区按格点索引，连线从父节点位置画向 key。
    int32 pcx = 0, pcy = 0;
    const bool bHaveParent = WT_ReadNodeCoord(Parent, pcx, pcy);
    const int32 ccx = Child.X, ccy = Child.Y;
 // 更正（推翻旧假设）：MAM **不读 Points 画线**——它对父节点 ChildrenAndRoads 的
 // 每个 key 只画一条父坐标 → key 坐标直连直线（原版 pts 仅 1 个终点也印证），所以本函数写入的
 // Points 路点对视觉**无作用**。三轨下垂→水平公共干线→两处下落的干线形状引擎画不出（除非在
 // 中间行摆真实方块）。下面仍按竖直→水平→竖直写路点（保留数据完整性、无副作用）；
 // 同列/相邻行自动退化为两点。
    const int32 MidY = pcy + (ccy > pcy ? 1 : (ccy < pcy ? -1 : 0));

 // 覆写 value 的 Points 数组：清空模板原版的多余路点（弯/斜连线），
 // 只留我们给定的路点，否则会把线画到原版旧路点（屏外）位置。
    if (FArrayProperty* PtsArr = CastField<FArrayProperty>(WT_FindStructMember(ValStruct, TEXT("Points"))))
    {
        FScriptArrayHelper PA(PtsArr, PtsArr->ContainerPtrToValuePtr<void>(V));
        PA.EmptyValues();
        UScriptStruct* PES = CastField<FStructProperty>(PtsArr->Inner)->Struct;
        if (bHaveParent && MidY != pcy && MidY != ccy)
        {
 // 三段折线（跨行的边走这条：末段汇聚线）
 // ① 父列竖直下落到干线行 —— 三轨各自下垂的那一小段
            const int32 Pi1 = PA.AddValue();
            const FWTLinkTarget E1{ nullptr, pcx, MidY };
            WT_WriteLinkIdentity(PES, PA.GetRawPtr(Pi1), nullptr, E1, 0);
 // ② 干线行水平横移到子列 —— 所有兄弟边在这一行重叠成公共干线
            const int32 Pi2 = PA.AddValue();
            const FWTLinkTarget E2{ nullptr, ccx, MidY };
            WT_WriteLinkIdentity(PES, PA.GetRawPtr(Pi2), nullptr, E2, 0);
 // ③ 子列竖直下落到末段方块
            const int32 Pi3 = PA.AddValue();
            WT_WriteLinkIdentity(PES, PA.GetRawPtr(Pi3), nullptr, Child, 0);
        }
        else
        {
 // 相邻行/同列/同排：两点折线（先横后竖）即可，或直接落到子坐标
            const int32 Pi1 = PA.AddValue();
            const FWTLinkTarget Elbow1{ nullptr, ccx, pcy };
            WT_WriteLinkIdentity(PES, PA.GetRawPtr(Pi1), nullptr, Elbow1, 0);
            const int32 Pi2 = PA.AddValue();
            WT_WriteLinkIdentity(PES, PA.GetRawPtr(Pi2), nullptr, Child, 0);
        }
    }
    else
    {
        WT_SetFirstCoordInStruct(ValStruct, V, Child);
    }

    H.Rehash();   // 关键：AddDefaultValue_Invalid_NeedsRehash 后必须 Rehash 才生成有效 map
}

// ---------------------------------------------------------------------------
// /30 把一份节点数据写进原版节点类。
// 结构：BPD_ResearchTreeNode_C 反射只有一个属性 mNodeDataStruct(StructProperty)，
// 其类型 MAMTree_NodeData_Struct（UserDefinedStruct）装着
// Schematic / Coordinates / Parents / ChildrenAndRoads / NodesToUnhide / UnhiddenBy。
// 写法：定位 mNodeDataStruct → 在其 Struct 里前缀匹配成员 → 按类型写；缺就跳过不崩。
// ---------------------------------------------------------------------------
static void WT_WriteNodeData(UFGResearchTreeNode* Node, UClass* SchematicClass,
                             int32 CoordX, int32 CoordY,
                             const TArray<FWTLinkTarget>& Parents)
{
    if (!Node)
    {
        return;
    }

    if (UWTResearchTreeNode* WTNode = Cast<UWTResearchTreeNode>(Node))
    {
        WTNode->mNodeSchematic = SchematicClass;   // 纯 C++ 回退路径用
    }

    void*   Data  = nullptr;
    UStruct* Scope = nullptr;
    WT_GetNodeDataScope(Node, Data, Scope);
    if (!Data || !Scope)   // ：新建节点理论上一定通过；不通过就只保留上面的 C++ 字段
    {
        return;
    }

 // ① Schematic：原版 GetNodeSchematic() 的返回值来源
    if (FClassProperty* SchematicProp = CastField<FClassProperty>(WT_FindStructMember(Scope, TEXT("Schematic"))))
    {
        SchematicProp->SetPropertyValue_InContainer(Data, SchematicClass);
    }

 // ② Coordinates（IntVector2D）：MAM 图区的网格坐标
 // （两次试错后的唯一正确解）：**一个方块 = 一个坐标**。
 // · 试错 A（旧）：4 级共用同一坐标 + 靠 UnhiddenBy 逐级揭示⇒ 同坐标互相遮盖，
 // 且被盖者的 UnhiddenBy 指向自己 ⇒ 自环 ⇒ 永远不显形（截图14 个空方块）。
 // · 试错 B（废案，明确否决）：4 级拆成 4 个相邻坐标⇒ 图被撑到 X 0..13，
 // 远超原版包络（X 0..6），只能研究云端的，其他的根本点不了。
 // · 正解：4 级**登记**在同一个坐标，但任何时刻 `mNodes` 里只放当前那一级，
 // 买完一级由 `WT_AdvanceResearchBlocks` 把该坐标换成下一级 ⇒ 图上永远 14 个方块。
 // 所以本函数拿到的 CoordX / CoordY 就是该方块**唯一**的坐标，不再做任何偏移。
    if (FStructProperty* CoordProp = CastField<FStructProperty>(WT_FindStructMember(Scope, TEXT("Coordinates"))))
    {
        void* CoordData = CoordProp->ContainerPtrToValuePtr<void>(Data);
        if (FIntProperty* XP = CastField<FIntProperty>(WT_FindStructMember(CoordProp->Struct, TEXT("X"))))
        {
            *XP->ContainerPtrToValuePtr<int32>(CoordData) = CoordX;
        }
        if (FIntProperty* YP = CastField<FIntProperty>(WT_FindStructMember(CoordProp->Struct, TEXT("Y"))))
        {
            *YP->ContainerPtrToValuePtr<int32>(CoordData) = CoordY;
        }
    }

 // ③ Parents： 元素是**蓝图结构体**（ 反射表实锤 inner=StructProperty），
 // 不是对象引用。 当成对象引用写 ⇒ 每次追加都在类型转换处静默跳过 ⇒ **一路没有连线**。
 // 现在交给 WT_AppendLinkElem（活模板 + 身份字段覆盖，见文件上方长注释）。
    for (const FWTLinkTarget& P : Parents)
    {
        WT_AppendLinkElem(Node, TEXT("Parents"), P);
    }
}

// ---------------------------------------------------------------------------
// **一个方块 = 一个坐标 = 连买 4 次**（定稿的初衷，本轮终于落地）
//
// 设计：节点 1 买完 LV1 后，LV2 **覆盖** LV1，同时保留 LV1 的研究效果。
//
// 为什么必须"覆盖"而不是"并存"（本轮一手实证）
// `Parents` / `UnhiddenBy` / `NodesToUnhide` 的元素类型是 **IntVector2D（整数格点）**，
// `ChildrenAndRoads` 的键也是格点 ⇒ **整张 MAM 图按坐标索引**。
// 原版 `[wt-vtree] coord audit: 11 nodes / 11 unique coords / 0 dup groups` —— 从不重复。
// 所以同一坐标上并存两个节点，在游戏眼里就是**同一个点**：后写入的覆盖前者，
// 且被覆盖者的 `UnhiddenBy` 指向自己那个坐标 ⇒ 自环 ⇒ 永远不显形。
// （这就是之前14 个空方块、点不动的真正机理。）
//
// 本结构就是为此而生：一个方块登记 4 级，`mNodes` 里**永远只放 Current 那一个**；
// 买完一级就把该坐标的节点换成下一级 —— 图形上是同一个方块被研究了 4 次，
// 数据上任何时刻该坐标只有 1 个节点。
// 等级效果的"保留"不需要额外处理：升级数值取的是该轨最高已购级，Lv1 记录一直在存档里。
// ---------------------------------------------------------------------------
struct FWTResearchBlock
{
    int32 CoordX    = 0;
    int32 CoordY    = 0;
    int32 Track     = -1;                       // -1 = 末段
    bool  bFinal    = false;
    int32 BaseLevel = 1;                        // 本块第一级的等级号（1/5/9/13/17）
    EWTFinalRoute Route = EWTFinalRoute::None;
    TArray<UFGResearchTreeNode*> Levels;        // 4 个节点，全部在同一坐标
    TArray<UClass*>              Schematics;    // 与 Levels 一一对应
    int32 Current   = 0;                        // 当前占用该坐标的级别下标
};

static TArray<FWTResearchBlock>& WT_Blocks()
{
    static TArray<FWTResearchBlock> Blocks;
    return Blocks;
}

/**
 * （恢复揭示链配套）：按轨道 + 等级在 WT_Blocks() 里定位节点实例。
 * · Track ∈ 0..2，Level ∈ 1..16；
 * · 只有 `!bFinal` 的块参与（末段块 Track=-1，用 Route 区分，不走这里）；
 * · 越界/未建树时返回 nullptr，调用方须判空（绝不裸解引用）。
 * 用途：ConfigureMergedTree 建完 14 个块后，按 Stage 边界把
 * 上一阶段方块的 Lv4→下一阶段方块的 Lv1串成揭示链。
 */
static UFGResearchTreeNode* WT_FindLevelNode(int32 Track, int32 Stage, int32 Level)
{
    if (Track < 0 || Track > 2 || Stage < 1 || Stage > 4)
    {
        return nullptr;
    }
    for (const FWTResearchBlock& B : WT_Blocks())
    {
        if (B.bFinal || B.Track != Track || B.BaseLevel != (Stage - 1) * 4 + 1)
        {
            continue;
        }
 // 修正（只隐藏 LV5、LV9/LV13/末段没隐藏根因）
 // 传入的 Level 是**块内等级 1..4**（调用处一律传 1 或 4），而 B.BaseLevel 是**全局首级**
 // （如 Stage2 块 = 5）。用 `Level - B.BaseLevel` 会得到负数（4-5=-1）⇒ IsValidIndex 失败
 // ⇒ 只有取 Stage1 块 Lv4(4-1=3) 能命中，其余全部返回 nullptr ⇒ 揭示链漏写。
 // 正确应为块内下标 `Level - 1`（Lv1→0 … Lv4→3）。
        if (Level < 1 || Level > 4)
        {
            return nullptr;
        }
        const int32 Idx = Level - 1;   // 块内下标 0..3
        if (B.Levels.IsValidIndex(Idx))
        {
            return B.Levels[Idx];
        }
        return nullptr;
    }
    return nullptr;
}

/**
 * 依据已购状态推进每个方块当前显示的那一级。
 * 买完 Lv1 ⇒ 该坐标的节点换成 Lv2；买完 Lv2 ⇒ 换成 Lv3 … 直到 Lv4 停在最后一级。
 * 只在真的发生变化时才重写树 CDO 的 `mNodes`（避免每帧无谓重建）。
 */
// ---------------------------------------------------------------------------
// 崩溃根治：强存活校验 + 损坏即重建。
//
// 旧版用 `IsValid(N)` 过滤悬空节点，但 `IsValid` 读的是对象标志位（位于对象内存里）；
// 当节点 UObject 被释放、其内存又被复用给别的对象时，那段内存上的"新对象"标志位是正常的，
// `IsValid` 会误判成"有效"并放行 ⇒ 悬空指针写回 mNodes ⇒ 开 MAM 遍历 GetNodeSchematic 时
// 解引用已损坏的 vtable ⇒ EXCEPTION_ACCESS_VIOLATION。
//
// 正确做法是 `IsValidLowLevelFast()`：它不读对象内存里的标志，而是用对象内部的 InternalIndex
// 反查全局 UObject 表来确认"这个地址现在到底是不是一个活着的、类型为 research node 的对象"。
// 释放后再分配的内存上 InternalIndex 属于别的对象（或已失效），反查必然失败 ⇒ 准确识别悬空指针，
// 且整个判断过程**不触碰 vtable**，不会在判读阶段就崩。
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// 安全探测（崩溃根治第二道闸门）
//
// 现象：合并树节点在 `IsTreeFullyResearched` 遍历里调 `GetNodeSchematic` 时读坏地址
// 0x1e30b0328 崩溃。节点对象本身"活着"（IsValidLowLevelFast 通过，WT_TreeIsCorrupt 漏判），
// 但 mNodeDataStruct 内部某指针字段已被写坏。普通存活校验拦不住这种"活着但字段损坏"的节点，
// 而直接读损坏字段又会立刻 AV —— 所以这里用 SEH 把 GetNodeSchematic 包起来：能正常返回的就
// 是好的；一旦 AV 就说明该节点数据已损坏，交由上层整树重建，绝不把坏节点交给原版遍历。
//
// SEH 约束：含 __try 的函数里不能有带析构的局部对象（否则 C2712）。故 GetNodeSchematic
// 的返回值用独立函数 WT_RawSchematic 取原始 UClass*，__try 块内只留平凡类型。
// ---------------------------------------------------------------------------
static bool WT_IsNodeAlive(UFGResearchTreeNode* N);   // 前向声明（下方才定义）

static UClass* WT_RawSchematic(UFGResearchTreeNode* Node)
{
    return Node ? Node->GetNodeSchematic().Get() : nullptr;
}

static bool WT_ProbeNodeSchematic(UFGResearchTreeNode* Node)
{
 // ：GetNodeSchematic() 是虚调用，对槽位已被复用的旧指针会读到别人的 vtable。
 // 先用强判活挡掉，再进 SEH 探测（SEH 只能拦 AV，拦不住引擎里的 check()）。
    if (!Node || WT_RawNodeAlive(Node) != 1)
    {
        return false;
    }
    UClass* S   = nullptr;
    bool    bAV = false;
    __try
    {
        S = WT_RawSchematic(Node);
    }
    __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        bAV = true;
    }
    if (bAV)
    {
        return false;
    }
    return (S != nullptr);
}

// MAM 连线根治：树身份改用**烘焙好的蓝图资产类** BP_WT_ResearchTree_C。
//
// 实证链（全部一手，无猜测）
// ① 我们的节点数据（Coordinates/Parents/ChildrenAndRoads/Points）经 [wt-cmp] 与原版逐字段对照
// **完全一致**，且去重已生效 ⇒ 数据层无问题。
// ② 但连线始终不画。代码历史（/）实锤：**纯 C++ 树类 UWTResearchTreeMerged
// 时代就是节点可见、没有连线**。
// ③ 原版 10 棵树**全部**是蓝图资产类 BPD_ResearchTree_*_C；MAM 图区按资产树处理
// （UPackage outer / 资产身份 / 蓝图类 Cast）。纯 C++ 类的 outer 是代码模块包，
// UFGResearchTree::GetPrimaryAssetId() 由 GetOutermost() 推导 ⇒ 拿不到可加载包身份。
// （先试过 override 返回假 PrimaryAssetId，仍无线 ⇒ 门禁不止是那个 id，直接上资产类。）
// ④ 资产其实**早就烘焙好了**：Mods/Smart_Factory/Content/Research/BP_WT_ResearchTree.uasset
// （由 WTMakeTree commandlet 生成，父类 WTResearchTreeMerged，内含全部 56 个节点与
// mNodeDataStruct 结构），只是注册从未指向它。
//
// 那次的失败原因（本次必须避开）：当时只把注册换成资产类，但节点仍写在
// **C++ CDO** 上；资产类 CDO 的 mNodes 用的是烘焙瞬间的节点（运行时并不存在/未重建），
// 于是依旧未显示节点。本版修法 = **注册用资产类，且运行时把节点写进资产类 CDO**，
// 两者对齐。写不进去（资产未 cook 进包）才回退 C++ 类，保证最差等于旧行为、绝不更差。
static UClass* GWTTreeClass = nullptr;
static bool    GWTTreeClassResolved = false;

/** 当前生效的研究树 UClass：优先蓝图资产类，缺失则回退纯 C++ 类。 */
UClass* WT_GetTreeClass()
{
    if (GWTTreeClassResolved)
    {
        return GWTTreeClass;
    }
    GWTTreeClassResolved = true;

 // 挂载根 = `/Smart_Factory/`（**不是** mod_reference "SmartFactory"）。
 // 一手依据：Remote_FactoryModule.cpp 第 42–48 行结论 —— cook 时 PackageStore 固化的
 // 包名就是 `/Smart_Factory/...`，LoadObject 直达 cooked 资产；IoStore 容器由引擎扫描
 // Mods/<目录>/Content/Paks/ 挂载，与目录名无关。全项目其它资产全部用该根，保持一致。
 // 旧根兜底（改名历史：Remote_Factory / WirelessTerminal）。
    static const TCHAR* kTreeAssetPaths[] = {
        TEXT("/Smart_Factory/Research/BP_WT_ResearchTree.BP_WT_ResearchTree_C"),
        TEXT("/Game/Smart_Factory/Research/BP_WT_ResearchTree.BP_WT_ResearchTree_C"),
        TEXT("/Remote_Factory/Research/BP_WT_ResearchTree.BP_WT_ResearchTree_C"),
        TEXT("/Game/Remote_Factory/Research/BP_WT_ResearchTree.BP_WT_ResearchTree_C"),
        TEXT("/WirelessTerminal/Research/BP_WT_ResearchTree.BP_WT_ResearchTree_C"),
        TEXT("/Game/WirelessTerminal/Research/BP_WT_ResearchTree.BP_WT_ResearchTree_C"),
    };
    for (const TCHAR* Path : kTreeAssetPaths)
    {
        if (UClass* AssetCls = LoadClass<UFGResearchTree>(nullptr, Path))
        {
            AssetCls->AddToRoot();   // 静态裸 UClass* 不是 GC 引用，必须钉住
            GWTTreeClass = AssetCls;
            WT_WARNF(TEXT("[wt-tree] using BAKED ASSET tree class '%s' (roads need an asset-identity tree)."),
                     *AssetCls->GetName());
            return GWTTreeClass;
        }
    }
    GWTTreeClass = UWTResearchTreeMerged::StaticClass();
    WT_WARNF(TEXT("[wt-tree] baked tree asset not found; falling back to native UWTResearchTreeMerged "
                  "(nodes ok, roads likely missing)."));
    return GWTTreeClass;
}

// ：树身份改为资产类后，凡判断是不是我们这棵树的地方都必须接受两套
// 资产类（当前生效）+ C++ 类（回退/历史存档路径）。统一走该判定，避免各点各写一套漏判。
bool WT_IsOurResearchTree(UClass* TreeClass)
{
    if (!TreeClass)
    {
        return false;
    }
    if (TreeClass == UWTResearchTreeMerged::StaticClass() || TreeClass == WT_GetTreeClass())
    {
        return true;
    }
 // 资产类在本模块内的父类链依然指向 UWTResearchTreeMerged；上面的精确比对已覆盖，
 // 这里再补一条子类也算的兜底（例如将来另烘焙一版资产）。
    return TreeClass->IsChildOf(UWTResearchTreeMerged::StaticClass());
}

/** 整树 15 节点是否全部"存活且 GetNodeSchematic 可读"。任一节点损坏即返回 false（触发重建）。 */
static bool WT_MergedTreeNodesSafe()
{
    TArray<UFGResearchTreeNode*> Nodes = UFGResearchTree::GetNodes(WT_GetTreeClass());
    if (Nodes.Num() == 0)
    {
        return false;
    }
    for (UFGResearchTreeNode* N : Nodes)
    {
 // ：这里改用探针返回码，失败时把到底哪一关没过打进
 // （0=野指针/Fast 不过，2=槽位已被别的对象复用【断言同款判据】，3=类型不符，-1=访问违例）。
        const int32 Alive = WT_RawNodeAlive(N);
        if (Alive != 1)
        {
            WT_WARNF(TEXT("[wt-block] merged tree node ptr %p failed alive-check (code=%d; "
                          "0=fast-invalid 2=slot-reused 3=wrong-class -1=access-violation) -> rebuild needed."),
                     N, Alive);
            return false;
        }
        if (!WT_ProbeNodeSchematic(N))
        {
 // 坏节点诊断：节点对象本身仍存活（内存有效），故安全读取其 mNodeDataStruct 原始
 // 指针/坐标（只读 8 字节，不对其解引用），定位到底是哪个字段坏成野指针。
            void*    D     = nullptr;
            UStruct* Scope = nullptr;
            WT_GetNodeDataScope(N, D, Scope);
            FString Diag;
            if (D && Scope)
            {
                if (FClassProperty* SP = CastField<FClassProperty>(WT_FindStructMember(Scope, TEXT("Schematic"))))
                {
                    UClass* S = *reinterpret_cast<UClass* const*>(SP->ContainerPtrToValuePtr<void>(D));
                    Diag += FString::Printf(TEXT(" SchematicRaw=%p"), S);
                }
                if (FStructProperty* CP = CastField<FStructProperty>(WT_FindStructMember(Scope, TEXT("Coordinates"))))
                {
                    void* CD = CP->ContainerPtrToValuePtr<void>(D);
                    int32 X = -1, Y = -1;
                    if (FIntProperty* XP = CastField<FIntProperty>(WT_FindStructMember(CP->Struct, TEXT("X")))) X = *XP->ContainerPtrToValuePtr<int32>(CD);
                    if (FIntProperty* YP = CastField<FIntProperty>(WT_FindStructMember(CP->Struct, TEXT("Y")))) Y = *YP->ContainerPtrToValuePtr<int32>(CD);
                    Diag += FString::Printf(TEXT(" Coord=(%d,%d)"), X, Y);
                }
            }
            WT_WARNF(TEXT("[wt-block] merged tree node '%s' failed safe-probe (dead or mNodeDataStruct corrupt)%s -> rebuild needed."),
                     N ? *N->GetName() : TEXT("null"), *Diag);
            return false;
        }
    }
    return true;
}

static bool WT_IsNodeAlive(UFGResearchTreeNode* N)
{
    if (!N)
    {
        return false;
    }
 // ：判活整体交给 SEH 探针 WT_RawNodeAlive。
 // 旧实现直接 N->IsValidLowLevelFast()，当 N 是"落在未映射页的悬空指针"时会 AV
 // （ 0x0000001000000120 崩溃）。现在 -1(访问违例)/0(非活对象) 一律判死。
    return WT_RawNodeAlive(N) == 1;
}

/** 合并树 mNodes 是否已损坏（含空树）。用强校验，不靠 IsValid。 */
static bool WT_TreeIsCorrupt()
{
    UWTResearchTreeBase* CDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject());
    if (!CDO)
    {
        return false;
    }
    TArray<UFGResearchTreeNode*> Nodes = UFGResearchTree::GetNodes(WT_GetTreeClass());
    if (Nodes.Num() == 0)
    {
        return true;
    }
    for (UFGResearchTreeNode* N : Nodes)
    {
 // ：失败时打出探针返回码，定位是野指针还是槽位被复用。
        const int32 Alive = WT_RawNodeAlive(N);
        if (Alive != 1)
        {
            WT_WARNF(TEXT("[wt-corrupt] tree node ptr %p rejected (code=%d; "
                          "0=fast-invalid 2=slot-reused 3=wrong-class -1=access-violation)."),
                     N, Alive);
            return true;
        }
    }
    return false;
}

/** 整树重建（节点 + 解锁依赖），并把 WT_Blocks 复位。推进等级由调用方随后重跑。 */
// 前向声明：节点集构建（定义见 WT_AdvanceResearchBlocks 之前）。
// 可见性由揭示链（UnhiddenBy/NodesToUnhide）驱动，mNodes 永远含全部方块，故不再需要 WT_IsBlockUnlocked。
static TArray<UFGResearchTreeNode*> WT_BuildLiveNodes(UWorld* World);

static void WT_RebuildMergedTree(UWorld* World)
{
    UWTResearchTreeBase* CDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject());
    if (!CDO)
    {
        return;
    }
    WT_WARNF(TEXT("[wt-repair] rebuilding merged MAM tree (corrupt/empty nodes detected)."));
    CDO->ConfigureMergedTree(
        WT_LOCTEXT("Tree_Remote_Factory", "智能工厂"),
        WT_LOCTEXT("TreeDesc_Remote_Factory",
            "Research the Smart Factory's upgrade buildings level by level in the MAM. "
            "Each level costs more than the last; the matching building scales automatically."));
 // 注意：ConfigureMergedTree 内部已 WT_Blocks().Reset() 并用全新节点重建了 WT_Blocks，
 // 下面的推进循环会基于"已购状态"把每个方块恢复到正确等级。
}

// ---------------------------------------------------------------------------
// 12-05：撤销错误解锁时的「补扣研究成本」
// 口径（用户定稿）：
//   · 解锁**无条件收回**；能扣多少材料扣多少，背包没有/不够也照样收回
//     （"没有材料的，就收回已解锁的研究"）；
//   · 必须给玩家明确提示（中文通知 + 日志），不能静默扣。
// 读档瞬间玩家 pawn 未必就绪 ⇒ FTSTicker 0.5s 重试，最多 40 次（20s）。
// UFGInventoryComponent::Remove 在 SDK 里是空桩（FGInventoryComponent.cpp:69），
// 直接调等于什么都没发生，必须 FindFunction + ProcessEvent 走游戏真实实现。
// ---------------------------------------------------------------------------
static TArray<FItemAmount>      GWT_ClawbackCost;
static TWeakObjectPtr<UWorld>   GWT_ClawbackWorld;
static FTSTicker::FDelegateHandle GWT_ClawbackHandle;
static int32                    GWT_ClawbackTries = 0;
static int32                    GWT_ClawbackRevoked = 0;

// 欠账（背包不够时剩余部分）：每 3s 尝试自动偿还，直到清零。
static TArray<FItemAmount>      GWT_Debt;
static TWeakObjectPtr<UWorld>   GWT_DebtWorld;
static FTSTicker::FDelegateHandle GWT_DebtHandle;
// 这笔欠账**由哪些节点**产生（只含"白送被收回"的节点；超进度收回的不补扣，不在此列）。
// 用途：玩家重新付费研究后，只抵对应节点的成本 —— 否则拿一个无关节点的成本去抵，
// 会把欠账错误地抹掉一部分。
static TSet<UClass*>            GWT_DebtSources;

// ---------------------------------------------------------------------------
// 12-05 四轮：「已扣部分免单免时长，未扣部分正常消费」（用户口径）
//
// 原实现把"白送"节点收回后按成本补扣，且只从欠账余额里冲抵 ⇒ 已扣走的退不回，
// 玩家重研还要再付一遍 = 双倍消费。
//
// 现口径：
//   · 已经被扣过材料的节点 → 直接补成"已购"（MAM 里显示已完成）：免材料、免倒计时；
//   · 没扣到的部分 → 不再追缴，玩家按正常流程研究、正常付费（只付这一次）；
//   · 买断按"节点成本件数从低到高"分配已扣金额，保证金额守恒。
//   · 结果落盘 Charged_<id>.sfcharged，重启/换档不丢。
// ---------------------------------------------------------------------------
static TSet<UClass*>  GWT_ChargedNodes;      // 已用扣款**整节点**买断的节点（免材料 + 免时长）
static bool           GWT_ChargedSettled = false;
static FString        GWT_ChargedSlot;

// ---------------------------------------------------------------------------
// 12-05 五轮：「只被追缴了部分材料」的节点怎么算（用户提问的边界）
//
// 场景：三列研究各需 3 种材料，实际每列只扣走了其中 1 种（另 2 种进了欠账、随后注销）。
// 四轮实现按"整节点成本是否被已扣量完全覆盖"判买断 ⇒ 一个都覆盖不了 ⇒ 三列全部按正常
// 流程重研付全额 ⇒ 已扣走的那种材料被**再扣一次** = 双倍消费（这正是要根治的坑）。
//
// 五轮口径（与用户定稿「已扣的免、未扣的正常消费」严格一致，金额守恒、零白送）：
//   · 全部材料都被已扣量覆盖 ⇒ 整节点免单（免材料 + 免时长，MAM 直接显示已完成）；
//   · 只覆盖一部分            ⇒ 节点仍要研究、正常时长；重研时只该付**差额**，
//                                已扣走的那部分材料在节点完成后退回玩家背包；
//   · 完全没覆盖              ⇒ 正常研究、正常付费。
//
// 为什么"部分覆盖"不免时长：原版倒计时是按节点算的（EST_Research 的 mTimeToComplete），
// 没有"按材料比例缩短"的接口，硬改要动 mOngoingResearch 的内部时间字段（ABI 不稳）。
// 所以只对**整节点买断**放行免时长，部分覆盖走正常时长 + 退差额。
//
// ★ 这条记录必须落盘（同一个 .sfcharged 文件，格式升 v2）：玩家可能研究完就退游戏，
//   下次读档 Completed 里已有该节点 ⇒ 靠"新增节点"diff 是抓不到的，只能靠这条凭证补退。
// ---------------------------------------------------------------------------
static TMap<UClass*, TArray<FItemAmount>> GWT_ChargedAmounts;  // 节点 -> 已扣走、应退还的材料（退完即删条目）

// ---------------------------------------------------------------------------
// 12-06：补偿"落地"与"告知"分离（线上实测踩到的坑）
//
// 结算（WT_SettleCharged）挂在 WT_ValidateAndRepairTree 开头，而后者在 WorldModule 的
// INITIALIZATION 阶段就会被调用一次 —— 那会儿**存档还没读、玩家控制器还没生成**：
//   ① AFGResearchManager::mCompletedResearch 还是空数组 ⇒ WT_MarkGiftedCompleted 只能返回 0，
//      7 个"整免"节点没能写进 MAM 完成记录（日志实锤：mCompletedResearch empty (no template)）；
//   ② GetFirstPlayerController() 为空 ⇒ 提示被静默丢弃。
// 而结算跑完就把 GWT_ChargedSettled 置 true 并落盘，之后**永不重跑** ⇒ 补偿永久丢失，
// 玩家重研那 7 个节点还会被全额收费 = 又一次双倍消费。
//
// 修法：结算只负责"算账 + 落盘 + 置待办"，真正的"写完成记录 / 发提示"交给一个 1 秒轮询的
// 小 ticker，等读档完成、HUD 就绪后再做；做完即停表。提示同样先入队，HUD 就绪再弹。
// ---------------------------------------------------------------------------
static TArray<FString>            GWT_PendingNotify;          // HUD 未就绪时暂存的提示（去重）
static FTSTicker::FDelegateHandle GWT_GiftHealHandle;
static TWeakObjectPtr<UWorld>     GWT_GiftHealWorld;
static int32                      GWT_GiftHealTries   = 0;
static bool                       GWT_GiftAnnouncePending = false;   // 补偿结果还没告诉过玩家
static bool                       GWT_GiftPurchSynced  = false;      // purchased 已按补偿结果同步过一次
// ★12-06：补写 mCompletedResearch 必须**一次性**（落盘标记）。
//   该数组是"已完成、待领取"的队列，玩家在 MAM 里领取后游戏会把它清空；
//   旧逻辑每轮发现"不在里头"就再补一行 ⇒ 每开一次 MAM 就再弹一次"研究完成"，
//   还会让 BPW_WorkBench 的 GetUnlocks 对空解锁表报 class was nullpeter。
static bool                       GWT_GiftMarkedDone  = false;
static FString                    GWT_GiftMarkedSlot;

// ---------------------------------------------------------------------------
// 12-05 根治：欠账落盘（关游戏不能赖账）
//
// 为什么不用 USaveGame：新增 UCLASS 必须重跑 UHT 生成 gen.cpp，本机 UBT 跑不了 UHT
// （报 "VS 2022 x64 must be installed"）⇒ 新 UCLASS 必 LNK2019。原版 UFGSaveSession
// 也只暴露存档 header / 元数据，没有 mod 数据扩展点。故自带二进制格式写在
//   <ProjectSavedDir>/SmartFactory/Debt_<当前存档名>.sfdebt
// 文件名绑定 AFGGameMode::GetSaveSessionName ⇒ 多存档各记各的，读别的档不会串。
//
// 格式：magic "SFDEBT1\0"(8B) | int32 Count | Count × { int32 PathLen, UTF8 path+'\0', int32 Amount }
// ---------------------------------------------------------------------------
static void WT_StopDebtTicker();                                          // 前向
static void WT_StartDebtTicker(UWorld* World, const TArray<FItemAmount>& Debt);
static void WT_BackfillShardDebt(UWorld* World, const FString& DebtPath);  // 前向（WT_LoadDebt 内调用）
static void WT_NotifyPlayerMessage(UWorld* World, const FString& Msg);      // 前向（补账提示）
static void WT_SaveCharged(UWorld* World);                                 // 前向（免单名单落盘）
static void WT_LoadCharged(UWorld* World);                                 // 前向（换档/进世界读回）
static void WT_SettleCharged(UWorld* World);                               // 前向（按已扣金额买断）
static UFGInventoryComponent* WT_GetLocalInventory(UWorld* World);          // 前向
static int32 WT_AddItems(UFGInventoryComponent* Inv, TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num);  // 前向（退差额）
static void WT_RefundChargedAmounts(UWorld* World);                         // 前向（部分免单退差额）
static void WT_StartGiftHeal(UWorld* World);                                // 前向（补偿落地轮询）
static bool WT_EnsureUpgradeSchematicsPurchased(UWorld* World);             // 前向（purchased 同步）
static void WT_LoadPaid(UWorld* World);                                     // 前向（永久已付费台账）
static void WT_LoadGiftMarked(UWorld* World);                               // 前向（补写标记：只补写一次）
static void WT_SavePaid(UWorld* World);
static void WT_RunRefundFile(UWorld* World);                                // 前向（一次性退料单）
static void WT_RunClawFile(UWorld* World);                                  // 前向（一次性回收单）
static int32 WT_PurgeGiftedCompleted(UWorld* World);                        // 前向（清掉补写的"已完成"条目）
static bool WT_HasGiftedCompletedLeft(UWorld* World);                       // 前向

static FString WT_DebtSessionName(UWorld* World)
{
    if (!World || World->GetNetMode() == NM_Client)
    {
        return FString();      // 客机不记（债务归属主机，避免各端各扣一份）
    }
    AFGGameMode* GM = Cast<AFGGameMode>(World->GetAuthGameMode());
    if (!GM)
    {
        return FString();
    }
 // 首选**存档唯一 ID**（FSaveHeader::SaveIdentifier）：玩家改存档名也不丢关联，
 //   不同存档之间绝不会串。注意 SDK 里 SetSaveSessionName/SetSessionName 都是空桩，
 //   不代表运行时为空 —— 跑的是游戏本体实现；但 ID 这条链更稳，所以放第一位。
    if (UFGSaveSession* SS = GM->GetSaveSession())
    {
        const FString Id = SS->GetSaveIdentifier();
        if (!Id.IsEmpty())
        {
            return FString(TEXT("id_")) + Id;
        }
    }
 // 兜底：存档名（新建游戏尚未落盘时 ID 为空）。两者都空 ⇒ 不落盘，下轮再试。
    const FString Name = GM->GetSaveSessionName();
    return Name.IsEmpty() ? FString() : (FString(TEXT("nm_")) + Name);
}

/* 12-06：把「存档槽 scoped 路径」抽成公共实现，供碎片台账等其它落盘文件复用。
 * Prefix 例："Debt_" / "Shard_"；Extension 例：".sfdebt" / ".sfshard"。
 * 返回空串表示当前不可落盘（主菜单 / 客机 / 新档尚未命名）。 */
FString WT_SaveScopedPath(UWorld* World, const TCHAR* Prefix, const TCHAR* Extension)
{
    const FString Session = WT_DebtSessionName(World);
    if (Session.IsEmpty())
    {
        return FString();      // 主菜单/客机/未命名档：不落盘，读档时重算
    }
    FString Safe = Session;
    static const TCHAR BadChars[] = { TEXT('/'), TEXT('\\'), TEXT(':'), TEXT('*'), TEXT('?'),
                                      TEXT('"'), TEXT('<'), TEXT('>'), TEXT('|'), 0 };
    for (const TCHAR* P = BadChars; *P; ++P)
    {
        Safe.ReplaceCharInline(*P, TEXT('_'));
    }
    return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("SmartFactory"),
                           FString::Printf(TEXT("%s%s%s"), Prefix, *Safe, Extension));
}

static FString WT_DebtSlotPath(UWorld* World)
{
    return WT_SaveScopedPath(World, TEXT("Debt_"), TEXT(".sfdebt"));
}

static void WT_SaveDebt(UWorld* World)
{
    const FString Path = WT_DebtSlotPath(World);
    if (Path.IsEmpty())
    {
        return;
    }
    TArray<FItemAmount> Valid;
    for (const FItemAmount& D : GWT_Debt)
    {
        if (D.ItemClass && D.Amount > 0)
        {
            Valid.Add(D);
        }
    }
    if (Valid.Num() == 0 && GWT_DebtSources.Num() == 0)
    {
        GWT_DebtSources.Empty();                                // 还清即无来源
        IFileManager::Get().Delete(*Path, false, true, true);   // 真的没有任何历史 ⇒ 删文件
        return;
    }

    TArray<uint8> Buf;
    Buf.Reserve(16 + Valid.Num() * 96);
    static const uint8 Magic[8] = { 'S', 'F', 'D', 'E', 'B', 'T', '1', 0 };
    Buf.Append(Magic, 8);
    int32 Count = Valid.Num();
    Buf.Append(reinterpret_cast<const uint8*>(&Count), sizeof(Count));
    for (const FItemAmount& D : Valid)
    {
        const FString ClassPath = D.ItemClass->GetPathName();
        const FTCHARToUTF8 U8(*ClassPath);
        int32 Len = U8.Length() + 1;                       // 含结尾 0，读侧按 C 串取
        Buf.Append(reinterpret_cast<const uint8*>(&Len), sizeof(Len));
        Buf.Append(reinterpret_cast<const uint8*>(U8.Get()), Len - 1);
        Buf.Add(0);
        int32 Amt = D.Amount;
        Buf.Append(reinterpret_cast<const uint8*>(&Amt), sizeof(Amt));
    }
 // 第二段：欠账来源节点（只用于"重新付费研究后精确冲抵"）。老版本文件没有这段，
 // 读侧按"剩余长度不够就跳过"处理，向后兼容。
    int32 SrcCount = 0;
    for (UClass* S : GWT_DebtSources)
    {
        if (S) { ++SrcCount; }
    }
    Buf.Append(reinterpret_cast<const uint8*>(&SrcCount), sizeof(SrcCount));
    for (UClass* S : GWT_DebtSources)
    {
        if (!S) { continue; }
        const FString P = S->GetPathName();
        const FTCHARToUTF8 U8(*P);
        int32 Len = U8.Length() + 1;
        Buf.Append(reinterpret_cast<const uint8*>(&Len), sizeof(Len));
        Buf.Append(reinterpret_cast<const uint8*>(U8.Get()), Len - 1);
        Buf.Add(0);
    }
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
    if (!FFileHelper::SaveArrayToFile(Buf, *Path))
    {
        WT_WARNF(TEXT("[wt-debt] failed to persist %d entries to %s"), Count, *Path);
    }
}

static void WT_LoadDebt(UWorld* World)
{
    const FString Path = WT_DebtSlotPath(World);
    if (Path.IsEmpty() || !FPaths::FileExists(Path))
    {
        return;
    }
    TArray<uint8> Buf;
    if (!FFileHelper::LoadFileToArray(Buf, *Path) || Buf.Num() < 16)
    {
        return;
    }
    static const uint8 Magic[8] = { 'S', 'F', 'D', 'E', 'B', 'T', '1', 0 };
    if (FMemory::Memcmp(Buf.GetData(), Magic, 8) != 0)
    {
        WT_WARNF(TEXT("[wt-debt] bad magic in %s; ignored."), *Path);
        return;
    }
    int32 Off = 8;
    int32 Count = 0;
    FMemory::Memcpy(&Count, Buf.GetData() + Off, sizeof(Count));
    Off += sizeof(Count);
 // Count==0 是合法的"占位账本"：钱已还清但来源节点要留着，供免单结算判定。
    if (Count < 0 || Count > 4096)
    {
        return;
    }

    TArray<FItemAmount> Loaded;
    for (int32 i = 0; i < Count && Off + 4 <= Buf.Num(); ++i)
    {
        int32 Len = 0;
        FMemory::Memcpy(&Len, Buf.GetData() + Off, sizeof(Len));
        Off += sizeof(Len);
        if (Len <= 0 || Off + Len + 4 > Buf.Num())
        {
            break;
        }
        const ANSICHAR* Raw = reinterpret_cast<const ANSICHAR*>(Buf.GetData() + Off);
        const FUTF8ToTCHAR Conv(Raw, Len - 1);
        const FString ClassPath(Conv.Length(), Conv.Get());
        Off += Len;
        int32 Amt = 0;
        FMemory::Memcpy(&Amt, Buf.GetData() + Off, sizeof(Amt));
        Off += sizeof(Amt);
        if (Amt <= 0)
        {
            continue;
        }
        UClass* Cls = LoadObject<UClass>(nullptr, *ClassPath);
        if (Cls && Cls->IsChildOf(UFGItemDescriptor::StaticClass()))
        {
            Loaded.Add(FItemAmount(TSubclassOf<UFGItemDescriptor>(Cls), Amt));
        }
        else
        {
            WT_WARNF(TEXT("[wt-debt] persisted class not resolvable: %s"), *ClassPath);
        }
    }
 // 第二段：欠账来源节点。老格式文件没有这一段（读到这里已到底），按"无来源"处理。
    GWT_DebtSources.Empty();
    if (Off + 4 <= Buf.Num())
    {
        int32 SrcCount = 0;
        FMemory::Memcpy(&SrcCount, Buf.GetData() + Off, sizeof(SrcCount));
        Off += sizeof(SrcCount);
        for (int32 i = 0; i < SrcCount && SrcCount <= 4096 && Off + 4 <= Buf.Num(); ++i)
        {
            int32 Len = 0;
            FMemory::Memcpy(&Len, Buf.GetData() + Off, sizeof(Len));
            Off += sizeof(Len);
            if (Len <= 0 || Off + Len > Buf.Num())
            {
                break;
            }
            const ANSICHAR* Raw = reinterpret_cast<const ANSICHAR*>(Buf.GetData() + Off);
            const FUTF8ToTCHAR Conv(Raw, Len - 1);
            const FString P(Conv.Length(), Conv.Get());
            Off += Len;
            if (UClass* C = LoadObject<UClass>(nullptr, *P))
            {
                GWT_DebtSources.Add(C);
            }
        }
    }
    if (Loaded.Num() > 0)
    {
        WT_StartDebtTicker(World, Loaded);
    }
    // ★12-05：老档（1.1.3 产生的欠账）补算"研究补偿碎片"—— 必须在 StartDebtTicker 之后，
    //   因为补账写的是 ticker 持有的 GWT_Debt。
    WT_BackfillShardDebt(World, Path);
}

/**
 * ★12-05 补账：1.1.3 的收回只扣了"研究材料"，没收回研究完成时发到背包的强化能量碎片
 * （用户实测：背包里的碎片还在）。这类老档的欠账文件里已记着 56 个被收回节点，
 * 按登记额把碎片补算一次并入欠账（背包够就从背包扣，不够记负继续偿还）。
 *
 * 幂等：同目录写一个 `<debt>.shardok` 空标记，存在即永不重复补。
 * 补完还给玩家时才删欠账主文件，标记继续留着 —— 之后的新收回由 1.1.4 自己的
 * 碎片回收链处理，不再走补账路径。
 */
static void WT_BackfillShardDebt(UWorld* World, const FString& DebtPath)
{
    if (GWT_DebtSources.Num() == 0)
    {
        return;
    }
    const FString FlagPath = DebtPath + TEXT(".shardok");
    if (FPaths::FileExists(FlagPath))
    {
        return;
    }

    int32 ShardTotal = 0;
    for (UClass* SrcCls : GWT_DebtSources)
    {
        ShardTotal += WT_GetShardGrantFor(SrcCls);
    }
    if (ShardTotal > 0)
    {
        const TSubclassOf<UFGItemDescriptor> ShardClass(UWTUpgradePowerShardDescriptor::StaticClass());
        FItemAmount* FoundShard = GWT_Debt.FindByPredicate(
            [&ShardClass](const FItemAmount& X) { return X.ItemClass == ShardClass; });
        if (FoundShard)
        {
            FoundShard->Amount += ShardTotal;
        }
        else
        {
            GWT_Debt.Add(FItemAmount(ShardClass, ShardTotal));
        }
        WT_WARNF(TEXT("[wt-debt] backfilled %d shard(s) from %d revoked node(s) (debt file from an older build)."),
                 ShardTotal, GWT_DebtSources.Num());
        WT_SaveDebt(World);        // 补进去的账必须马上落盘，否则下次读档丢了
        WT_NotifyPlayerMessage(World, FString::Printf(
            TEXT("「智能工厂」研究被收回：背包中的强化能量碎片 %d 个一并收回（背包不足的部分记为欠账，获得碎片后自动扣还）。"),
            ShardTotal));
    }
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(FlagPath), true);
    FFileHelper::SaveStringToFile(FString(), *FlagPath);   // 标记落盘：一次即永久
}

// 当前已处理过的存档槽（避免每秒重复读盘 / 换档时自动重载）。
static FString GWT_DebtSlotHandled;

static void WT_SyncDebtPersistence(UWorld* World)
{
    const FString Session = WT_DebtSessionName(World);
    if (Session.IsEmpty() || Session == GWT_DebtSlotHandled)
    {
        return;
    }
 // ★ 首次绑定（还没记过任何存档名）且内存里已经有欠账：那是**本档刚算出来的**
 //   （进度收回可能发生在 GameMode 填好存档名之前，那时 SaveDebt 因路径为空而跳过）。
 //   这种情况绝不能当成"换档"清掉，就地认领并补落盘。丢账比多扣更不可接受。
    if (GWT_DebtSlotHandled.IsEmpty() && GWT_Debt.Num() > 0)
    {
        GWT_DebtSlotHandled = Session;
        WT_SaveDebt(World);
        WT_LoadCharged(World);      // 免单记录与本档绑定，首次绑定时一并读回
        WT_LoadPaid(World);         // 永久已付费台账同档绑定
        WT_LoadGiftMarked(World);   // 补写标记同档绑定（防止重复补写弹提示）
        return;
    }
 // 换档：上一档每次扣减都实时落盘（防御性再存一遍），然后清内存并从新档读回。
    GWT_DebtSlotHandled = Session;
    GWT_Debt.Empty();
    WT_StopDebtTicker();
    WT_LoadDebt(World);
    WT_LoadCharged(World);          // 清空后按新档重新读（内部会先清集合/队列）
    WT_LoadPaid(World);             // 永久已付费台账同档重新读
    WT_LoadGiftMarked(World);       // 补写标记同档重新读
}

static void WT_NotifyPlayerMessage(UWorld* World, const FString& Msg);   // 前向（债务 ticker 先用到）

static FString WT_FormatItemAmounts(const TArray<FItemAmount>& Cost, bool bAsDebt = false)
{
    FString S;
    for (const FItemAmount& A : Cost)
    {
        if (!A.ItemClass || A.Amount <= 0)
        {
            continue;
        }
        const FString Name = UFGItemDescriptor::GetItemName(A.ItemClass).ToString();
        if (!S.IsEmpty())
        {
            S += TEXT("、");
        }
        if (bAsDebt)
        {
            S += FString::Printf(TEXT("%s×-%d"), *Name, A.Amount);
        }
        else
        {
            S += FString::Printf(TEXT("%s×%d"), *Name, A.Amount);
        }
    }
    return S;
}

/** 取本地玩家背包。mInventory 是普通 UPROPERTY（不是组件），用反射读。 */
static UFGInventoryComponent* WT_GetLocalInventory(UWorld* World)
{
    AFGPlayerController* PC = World ? Cast<AFGPlayerController>(World->GetFirstPlayerController()) : nullptr;
    AFGCharacterPlayer* Char = PC ? Cast<AFGCharacterPlayer>(PC->GetPawn()) : nullptr;
    if (!Char)
    {
        return nullptr;
    }
    if (FObjectProperty* IP = FindFProperty<FObjectProperty>(Char->GetClass(), TEXT("mInventory")))
    {
        return Cast<UFGInventoryComponent>(IP->GetObjectPropertyValue_InContainer(Char));
    }
    return nullptr;
}

struct FWTInvClassNumParms
{
    TSubclassOf<UFGItemDescriptor> ItemClass;
    int32 Num;
};

struct FWTInvGetNumParms
{
    TSubclassOf<UFGItemDescriptor> ItemClass;
    int32 ReturnValue;
};

static int32 WT_GetItemCount(UFGInventoryComponent* Inv, TSubclassOf<UFGItemDescriptor> ItemClass)
{
    UFunction* Fn = Inv ? Inv->FindFunction(TEXT("GetNumItems")) : nullptr;
    if (!Fn)
    {
        return 0;
    }
    FWTInvGetNumParms P;
    P.ItemClass = ItemClass;
    P.ReturnValue = 0;
    Inv->ProcessEvent(Fn, &P);
    return P.ReturnValue;
}

/** 从背包扣最多 Num 个；返回实际扣掉的数量。 */
static int32 WT_TakeItems(UFGInventoryComponent* Inv, TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num)
{
    UFunction* Fn = Inv ? Inv->FindFunction(TEXT("Remove")) : nullptr;
    if (!Fn || !ItemClass || Num <= 0)
    {
        return 0;
    }
    const int32 Have = WT_GetItemCount(Inv, ItemClass);
    const int32 Take = FMath::Min(Have, Num);
    if (Take <= 0)
    {
        return 0;
    }
    FWTInvClassNumParms P;
    P.ItemClass = ItemClass;
    P.Num = Take;
    Inv->ProcessEvent(Fn, &P);
    return Take;
}

// ---------------------------------------------------------------------------
// 往背包加物品（12-05 五轮：部分免单退差额用）。
// 走 ProcessEvent 调原版 `AddStack( FInventoryStack, bool allowPartialAdd )` —— 返回实际加进去
// 的数量；背包满了只能加一部分 ⇒ 剩下的留到下一轮重试，绝不静默丢失。
// 不用 C++ 直调的原因：AddStack 是 virtual，旧 SDK 头 + 新本体 vtable 索引可能错位。
// ---------------------------------------------------------------------------
struct FWTInvAddStackParms
{
    FInventoryStack Stack;
    bool           bAllowPartialAdd;
    int32          ReturnValue;
};

static int32 WT_AddItems(UFGInventoryComponent* Inv, TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num)
{
    if (!Inv || !ItemClass || Num <= 0)
    {
        return 0;
    }
    UFunction* Fn = Inv->FindFunction(TEXT("AddStack"));
    if (!Fn)
    {
        return 0;
    }
    FWTInvAddStackParms P;
    P.Stack            = FInventoryStack(Num, ItemClass);
    P.bAllowPartialAdd = true;      // 能放多少放多少，剩下的下一轮再来
    P.ReturnValue      = 0;
    Inv->ProcessEvent(Fn, &P);
    return FMath::Clamp(P.ReturnValue, 0, Num);
}

static void WT_StopDebtTicker()
{
    if (GWT_DebtHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(GWT_DebtHandle);
        GWT_DebtHandle.Reset();
    }
    GWT_DebtWorld.Reset();
}

static bool WT_DebtTick(float)
{
    UWorld* W = GWT_DebtWorld.Get();
    if (!W)
    {
        GWT_Debt.Empty();
        WT_StopDebtTicker();
        return false;
    }
    UFGInventoryComponent* Inv = WT_GetLocalInventory(W);
    if (!Inv)
    {
        return true;   // 玩家不在，稍后继续
    }
    for (FItemAmount& D : GWT_Debt)
    {
        if (!D.ItemClass || D.Amount <= 0)
        {
            continue;
        }
        D.Amount -= WT_TakeItems(Inv, D.ItemClass, D.Amount);
    }
    GWT_Debt.RemoveAll([](const FItemAmount& D) { return !D.ItemClass || D.Amount <= 0; });
    WT_SaveDebt(W);        // 每扣一次就落盘：崩溃/强退也不丢已还部分

    if (GWT_Debt.Num() == 0)
    {
        WT_WARNF(TEXT("[wt-clawback] debt fully repaid."));
        WT_NotifyPlayerMessage(W, TEXT("「智能工厂」研究材料欠账已全部还清。"));
        WT_StopDebtTicker();
        return false;
    }
    return true;
}

static void WT_StartDebtTicker(UWorld* World, const TArray<FItemAmount>& Debt)
{
    GWT_Debt = Debt;
    GWT_DebtWorld = World;
    if (GWT_DebtHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(GWT_DebtHandle);
    }
    GWT_DebtHandle = FTSTicker::GetCoreTicker().AddTicker(
        FTickerDelegate::CreateStatic(&WT_DebtTick), 3.0f);
    WT_SaveDebt(World);    // 一产生欠账立刻落盘（玩家可能马上退出）
}

static bool WT_TryShowNotify(UWorld* World, const FString& Msg)
{
    AFGPlayerController* PC = World ? Cast<AFGPlayerController>(World->GetFirstPlayerController()) : nullptr;
    if (!PC)
    {
        return false;
    }
    UFGGameUI* UI = PC->GetGameUI();
    if (!UI)
    {
        return false;      // 读档中/过场中：HUD 还没建好，等下一轮
    }
    UI->ShowTextNotification(FText::FromString(Msg));
    return true;
}

/** HUD 就绪前发的提示全部进队列，就绪后按顺序补弹（12-06：结算太早导致提示丢失）。 */
static void WT_FlushPendingNotify(UWorld* World)
{
    for (int32 i = 0; i < GWT_PendingNotify.Num(); )
    {
        if (WT_TryShowNotify(World, GWT_PendingNotify[i]))
        {
            GWT_PendingNotify.RemoveAt(i);      // 弹成功才出队，失败留到下一轮
        }
        else
        {
            ++i;
        }
    }
}

static void WT_NotifyPlayerMessage(UWorld* World, const FString& Msg)
{
    if (!World)
    {
        return;
    }
    if (WT_TryShowNotify(World, Msg))
    {
        return;
    }
    if (!GWT_PendingNotify.Contains(Msg))
    {
        GWT_PendingNotify.Add(Msg);
    }
    WT_WARNF(TEXT("[wt-gift] HUD not ready; notification queued: %s"), *Msg.Left(48));
}

// ---------------------------------------------------------------------------
// 12-05 四轮实现：免单名单（Charged_<id>.sfcharged）
//
// 「已扣部分免单免时长」= 用已经实际从背包扣走的材料，按节点成本从低到高买断；
// 买断到的节点直接补成"已购"（MAM 显示已完成，不用再研究、不用等倒计时）。
// 没买断的节点保持未研究，玩家按正常流程付费（只付一次）。
// 未扣到的欠账一律注销，不再追缴。
// ---------------------------------------------------------------------------
static FString WT_ChargedSlotPath(UWorld* World)
{
    const FString DebtPath = WT_DebtSlotPath(World);
    if (DebtPath.IsEmpty())
    {
        return FString();
    }
    FString Path = DebtPath;
    Path.RemoveFromEnd(TEXT(".sfdebt"));
    return Path + TEXT(".sfcharged");
}

// ---------------------------------------------------------------------------
// 免单凭证落盘。v2（12-05 五轮）区分两种免单：
//   整节点免单  ⇒ N = 0（该节点已补成"已完成"，免材料 + 免时长）
//   部分免单    ⇒ N > 0（该节点仍需研究，N 条 = 已被扣走、重研后应退还的材料）
// 格式：magic "SFGIFT2\0"(8B) | int32 Count |
//       Count × { int32 PathLen, UTF8 nodePath+'\0' | int32 N |
//                 N × { int32 PathLen, UTF8 itemPath+'\0', int32 Amount } }
// v1 老文件（"SFGIFT1\0" + Count × { int32 Len, path }）仍能读：全部当整节点免单。
// ---------------------------------------------------------------------------
static void WT_SaveCharged(UWorld* World)
{
    const FString Path = WT_ChargedSlotPath(World);
    if (Path.IsEmpty())
    {
        return;
    }
    int32 Count = 0;
    for (UClass* C : GWT_ChargedNodes)
    {
        if (C) { ++Count; }
    }
    for (const auto& KV : GWT_ChargedAmounts)
    {
        if (KV.Key && KV.Value.Num() > 0) { ++Count; }
    }
    if (Count == 0)
    {
        IFileManager::Get().Delete(*Path, false, true, true);
        return;
    }
    TArray<uint8> Buf;
    Buf.Reserve(16 + Count * 128);
    static const uint8 Magic[8] = { 'S', 'F', 'G', 'I', 'F', 'T', '2', 0 };
    Buf.Append(Magic, 8);
    Buf.Append(reinterpret_cast<const uint8*>(&Count), sizeof(Count));

    auto WritePath = [&Buf](const FString& InPath)
    {
        const FTCHARToUTF8 U8(*InPath);
        int32 Len = U8.Length() + 1;
        Buf.Append(reinterpret_cast<const uint8*>(&Len), sizeof(Len));
        Buf.Append(reinterpret_cast<const uint8*>(U8.Get()), Len - 1);
        Buf.Add(0);
    };

 // ① 整节点免单
    for (UClass* C : GWT_ChargedNodes)
    {
        if (!C)
        {
            continue;
        }
        WritePath(C->GetPathName());
        const int32 Zero = 0;
        Buf.Append(reinterpret_cast<const uint8*>(&Zero), sizeof(Zero));
    }
 // ② 部分免单（应退还的材料）
    for (const auto& KV : GWT_ChargedAmounts)
    {
        if (!KV.Key || KV.Value.Num() == 0)
        {
            continue;
        }
        WritePath(KV.Key->GetPathName());
        int32 N = 0;
        for (const FItemAmount& A : KV.Value)
        {
            if (A.ItemClass && A.Amount > 0) { ++N; }
        }
        Buf.Append(reinterpret_cast<const uint8*>(&N), sizeof(N));
        for (const FItemAmount& A : KV.Value)
        {
            if (!A.ItemClass || A.Amount <= 0)
            {
                continue;
            }
            WritePath(A.ItemClass->GetPathName());
            Buf.Append(reinterpret_cast<const uint8*>(&A.Amount), sizeof(A.Amount));
        }
    }
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
    if (!FFileHelper::SaveArrayToFile(Buf, *Path))
    {
        WT_WARNF(TEXT("[wt-gift] failed to persist %d charged node(s) to %s"), Count, *Path);
    }
}

static void WT_LoadCharged(UWorld* World)
{
    const FString Path = WT_ChargedSlotPath(World);
    if (Path.IsEmpty() || Path == GWT_ChargedSlot)
    {
        return;      // 主菜单/客机/同档已处理
    }
    GWT_ChargedSlot = Path;
    GWT_ChargedNodes.Empty();
    GWT_ChargedAmounts.Empty();
    GWT_ChargedSettled = false;
    if (!FPaths::FileExists(Path))
    {
        return;      // 还没结算过：交给 WT_SettleCharged
    }
    TArray<uint8> Buf;
    if (!FFileHelper::LoadFileToArray(Buf, *Path) || Buf.Num() < 16)
    {
        return;
    }
    static const uint8 MagicV2[8] = { 'S', 'F', 'G', 'I', 'F', 'T', '2', 0 };
    static const uint8 MagicV1[8] = { 'S', 'F', 'G', 'I', 'F', 'T', '1', 0 };
    const bool bV2 = FMemory::Memcmp(Buf.GetData(), MagicV2, 8) == 0;
    if (!bV2 && FMemory::Memcmp(Buf.GetData(), MagicV1, 8) != 0)
    {
        WT_WARNF(TEXT("[wt-gift] bad magic in %s; ignored."), *Path);
        return;
    }
    int32 Off = 8;
    int32 Count = 0;
    FMemory::Memcpy(&Count, Buf.GetData() + Off, sizeof(Count));
    Off += sizeof(Count);
    if (Count < 0 || Count > 4096)
    {
        return;
    }

 // 读一条 UTF8 路径（含结尾 0）；失败返回 false（游标不动）。
    auto ReadPath = [&Buf, &Off](FString& Out) -> bool
    {
        if (Off + 4 > Buf.Num())
        {
            return false;
        }
        int32 Len = 0;
        FMemory::Memcpy(&Len, Buf.GetData() + Off, sizeof(Len));
        const int32 Save = Off;
        Off += sizeof(Len);
        if (Len <= 0 || Off + Len > Buf.Num())
        {
            Off = Save;
            return false;
        }
        const FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Buf.GetData() + Off), Len - 1);
        Out = FString(Conv.Length(), Conv.Get());
        Off += Len;
        return true;
    };

    for (int32 i = 0; i < Count; ++i)
    {
        FString NodePath;
        if (!ReadPath(NodePath))
        {
            break;
        }
        UClass* C = LoadObject<UClass>(nullptr, *NodePath);
        if (!C || !C->IsChildOf(UFGSchematic::StaticClass()))
        {
            // 节点类不存在也要把后面的字段跳过，否则整份文件错位。
            if (bV2)
            {
                int32 N = 0;
                if (Off + 4 > Buf.Num()) { break; }
                FMemory::Memcpy(&N, Buf.GetData() + Off, sizeof(N));
                Off += sizeof(N);
                for (int32 k = 0; k < N; ++k)
                {
                    FString ItemPath;
                    if (!ReadPath(ItemPath)) { break; }
                    if (Off + 4 > Buf.Num()) { break; }
                    Off += 4;      // Amount
                }
            }
            continue;
        }
        if (!bV2)
        {
            GWT_ChargedNodes.Add(C);
            continue;
        }
        int32 N = 0;
        if (Off + 4 > Buf.Num())
        {
            break;
        }
        FMemory::Memcpy(&N, Buf.GetData() + Off, sizeof(N));
        Off += sizeof(N);
        if (N <= 0)
        {
            GWT_ChargedNodes.Add(C);      // 整节点免单
            continue;
        }
        TArray<FItemAmount> Items;
        for (int32 k = 0; k < N; ++k)
        {
            FString ItemPath;
            if (!ReadPath(ItemPath))
            {
                break;
            }
            int32 Amount = 0;
            if (Off + 4 > Buf.Num())
            {
                break;
            }
            FMemory::Memcpy(&Amount, Buf.GetData() + Off, sizeof(Amount));
            Off += sizeof(Amount);
            if (Amount <= 0)
            {
                continue;
            }
            if (UClass* IC = LoadObject<UClass>(nullptr, *ItemPath))
            {
                if (IC->IsChildOf(UFGItemDescriptor::StaticClass()))
                {
                    Items.Add(FItemAmount(TSubclassOf<UFGItemDescriptor>(IC), Amount));
                }
            }
        }
        if (Items.Num() > 0)
        {
            GWT_ChargedAmounts.Add(C, Items);
        }
        else
        {
            GWT_ChargedNodes.Add(C);      // 条目读残了（物品类缺失）⇒ 退回整节点免单，别让玩家吃亏
        }
    }
    GWT_ChargedSettled = true;
    WT_WARNF(TEXT("[wt-gift] loaded %d fully-paid node(s) + %d partial-fee node(s) from %s."),
             GWT_ChargedNodes.Num(), GWT_ChargedAmounts.Num(), *Path);
}

// ---------------------------------------------------------------------------
// 12-06 补写标记（Gift_<id>.sfmarked）
//
// 只为了记一件事：本档已经往 mCompletedResearch 里补写过一次了。
// mCompletedResearch 不是"已完成"的存档字段，而是"已完成、待领取"的队列 ——
// 玩家在 MAM 里领取奖励的那一瞬游戏会把它清空。若把它当幂等判据，就会变成：
//   补写入队 → 游戏弹"研究完成"并领取清空 → 下一轮又"发现没写" → 再补 → 再弹。
// 实测（2026-12-06 15:16:12 / 15:16:27 / 15:17:08 / 15:17:28）就是这个循环。
// 正确口径：补写只做一次，落盘标记；MAM 的"已完成"显示由 mPurchasedSchematics 负责
// （② 补同步里 GWT_ChargedNodes 的节点会被补进 purchased，领取后也不会掉）。
// ---------------------------------------------------------------------------
static FString WT_GiftMarkedPath(UWorld* World)
{
    return WT_SaveScopedPath(World, TEXT("Gift_"), TEXT(".sfmarked"));
}

static void WT_SaveGiftMarked(UWorld* World)
{
    const FString Path = WT_GiftMarkedPath(World);
    if (Path.IsEmpty())
    {
        return;
    }
    TArray<uint8> Buf;
    static const uint8 Magic[8] = { 'S', 'F', 'M', 'A', 'R', 'K', '1', 0 };
    Buf.Append(Magic, 8);
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
    if (!FFileHelper::SaveArrayToFile(Buf, *Path))
    {
        WT_WARNF(TEXT("[wt-gift] failed to persist mark flag to %s"), *Path);
    }
}

static void WT_LoadGiftMarked(UWorld* World)
{
    const FString Path = WT_GiftMarkedPath(World);
    if (Path.IsEmpty() || Path == GWT_GiftMarkedSlot)
    {
        return;      // 主菜单/客机/同档已处理
    }
    GWT_GiftMarkedSlot = Path;
    GWT_GiftMarkedDone = FPaths::FileExists(Path);
    if (GWT_GiftMarkedDone)
    {
        WT_WARNF(TEXT("[wt-gift] mark already done for this save (%s); will not re-mark."), *Path);
    }
}

// ---------------------------------------------------------------------------
// 12-06 已付费永久台账（Paid_<id>.sfpaid）
//
// 为什么必须落盘：mCompletedResearch 是"已完成、待领取"的列表，玩家在 MAM 里领取奖励
// 的那一瞬会被游戏重排 ⇒ 某一次读到的 Num() 会短暂为 0。而旧判定是
// 「purchased 里有 + 研究记录里没有 = 从没付过材料」⇒ 正好撞上这个空窗，把**刚研究完**
// 的节点当成白送收回，还按整节点成本追扣一遍。
// 线上实测（2026-12-06）：14:43:36 记录=1 → 14:43:47 读到 0（收回+追扣 1090）→ 14:45:49 又读回 1。
//
// 口径：只要某节点被看到"在 purchased 里、同时出现在任一研究记录里"，就认定为永久已付费，
// 写进台账；此后哪怕研究记录瞬时为空、哪怕领取后记录被消费掉，都绝不再收回。
// 台账只增不减（研究不可逆），因此不存在"误判成白送"的窗口。
// 格式：magic "SFPAID1\0"(8B) | int32 Count | Count × { int32 PathLen, UTF8 path+'\0' }
// ---------------------------------------------------------------------------
static TSet<UClass*> GWT_PaidNodes;
static FString      GWT_PaidSlot;
static bool         GWT_PaidDirty = false;

static FString WT_PaidSlotPath(UWorld* World)
{
    const FString DebtPath = WT_DebtSlotPath(World);
    if (DebtPath.IsEmpty())
    {
        return FString();
    }
    FString Path = DebtPath;
    Path.RemoveFromEnd(TEXT(".sfdebt"));
    return Path + TEXT(".sfpaid");
}

static void WT_SavePaid(UWorld* World)
{
    const FString Path = WT_PaidSlotPath(World);
    if (Path.IsEmpty() || GWT_PaidNodes.Num() == 0)
    {
        return;
    }
    int32 Count = 0;
    for (UClass* C : GWT_PaidNodes) { if (C) { ++Count; } }
    TArray<uint8> Buf;
    Buf.Reserve(16 + Count * 64);
    static const uint8 Magic[8] = { 'S', 'F', 'P', 'A', 'I', 'D', '1', 0 };
    Buf.Append(Magic, 8);
    Buf.Append(reinterpret_cast<const uint8*>(&Count), sizeof(Count));
    for (UClass* C : GWT_PaidNodes)
    {
        if (!C) { continue; }
        const FTCHARToUTF8 U8(*C->GetPathName());
        const int32 Len = U8.Length() + 1;
        Buf.Append(reinterpret_cast<const uint8*>(&Len), sizeof(Len));
        Buf.Append(reinterpret_cast<const uint8*>(U8.Get()), Len - 1);
        Buf.Add(0);
    }
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
    if (FFileHelper::SaveArrayToFile(Buf, *Path))
    {
        GWT_PaidDirty = false;
    }
}

static void WT_LoadPaid(UWorld* World)
{
    const FString Path = WT_PaidSlotPath(World);
    if (Path.IsEmpty() || Path == GWT_PaidSlot)
    {
        return;
    }
    GWT_PaidSlot = Path;
    GWT_PaidNodes.Empty();
    TArray<uint8> Buf;
    if (!FFileHelper::LoadFileToArray(Buf, *Path) || Buf.Num() < 16)
    {
        return;
    }
    static const uint8 Magic[8] = { 'S', 'F', 'P', 'A', 'I', 'D', '1', 0 };
    if (FMemory::Memcmp(Buf.GetData(), Magic, 8) != 0)
    {
        return;
    }
    int32 Off = 8;
    int32 Count = 0;
    FMemory::Memcpy(&Count, Buf.GetData() + Off, sizeof(Count));
    Off += sizeof(Count);
    if (Count < 0 || Count > 4096)
    {
        return;
    }
    for (int32 i = 0; i < Count && Off + 4 <= Buf.Num(); ++i)
    {
        int32 Len = 0;
        FMemory::Memcpy(&Len, Buf.GetData() + Off, sizeof(Len));
        Off += sizeof(Len);
        if (Len <= 0 || Off + Len > Buf.Num())
        {
            break;
        }
        const FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Buf.GetData() + Off), Len - 1);
        const FString ClassPath(Conv.Length(), Conv.Get());
        Off += Len;
        if (UClass* C = LoadObject<UClass>(nullptr, *ClassPath))
        {
            if (C->IsChildOf(UFGSchematic::StaticClass()))
            {
                GWT_PaidNodes.Add(C);
            }
        }
    }
    WT_WARNF(TEXT("[wt-paid] loaded %d permanently-paid node(s) from %s."), GWT_PaidNodes.Num(), *Path);
}

/** 12-06 用户定稿：收回/追缴总闸（恒 false）。
 *  写成函数而不是 constexpr 常量，是为了让调用点走普通 if（不被 if constexpr 丢弃），
 *  这样分支里的变量仍算"被引用"，不产生 C4189 一类未引用告警（UE 部分配置把告警当错误）。 */
static bool WT_RevokeEnabled()
{
    return false;
}

/** 台账登记（返回本次新增条数；有新条目就置脏，由调用方落盘）。 */
static int32 WT_RecordPaid(UClass* Cls, bool bAlreadyPurchased){
    if (!Cls || !bAlreadyPurchased || GWT_PaidNodes.Contains(Cls))
    {
        return 0;
    }
    GWT_PaidNodes.Add(Cls);
    GWT_PaidDirty = true;
    return 1;
}

// ---------------------------------------------------------------------------
// 12-06 退款落地级联（用户定稿）
//
//   ① 玩家背包 → ② 已经在存这种材料的集装箱 → ③ 云端（位面存储）配额
//   → ④ 连云端配额都满了：在玩家脚下生成一个原版掉落箱（SpawnInventoryCrate）。
//
// 为什么必须级联：以前背包满就"留到下一轮"，玩家不清背包就永远拿不到那几个材料；
// 而退款是一次性补偿，不该让玩家去凑空间。
// 四级全部走原版容器/原版接口，不经 mod 自有存储，玩家随时能取。
// ---------------------------------------------------------------------------
struct FWTCloudAmountParms
{
    TSubclassOf<UFGItemDescriptor> ItemClass;
    int32                          NewAmount;
};

/** ② 只放进"本来就在存这种材料"的集装箱，避免污染分类存放的箱子。 */
static int32 WT_AddItemsToMatchingContainers(UWorld* World, TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num)
{
    if (!World || !ItemClass || Num <= 0)
    {
        return 0;
    }
    TArray<AActor*> Found;
    UGameplayStatics::GetAllActorsOfClass(World, AFGBuildableStorage::StaticClass(), Found);
    int32 Left = Num;
    for (AActor* A : Found)
    {
        if (Left <= 0)
        {
            break;
        }
        AFGBuildableStorage* S = Cast<AFGBuildableStorage>(A);
        UFGInventoryComponent* SInv = S ? S->GetStorageInventory() : nullptr;
        if (!SInv || !IsValid(SInv))
        {
            continue;
        }
        if (WT_GetItemCount(SInv, ItemClass) <= 0)
        {
            continue;      // 不是"对应材料的集装箱"
        }
        Left -= WT_AddItems(SInv, ItemClass, Left);
    }
    return Num - Left;
}

/** ③ 塞进云端（位面存储）：受每类物品的云端配额限制，超出的留给下一级。 */
static int32 WT_AddItemsToCloud(UWorld* World, TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num)
{
    if (!World || !ItemClass || Num <= 0)
    {
        return 0;
    }
    AFGCentralStorageSubsystem* CS = AFGCentralStorageSubsystem::Get(World);
    if (!CS || !CS->IsCentralStorageBuilt())
    {
        return 0;      // 没建位面存储站 = 没有云端容量
    }
    FArrayProperty* AP = FindFProperty<FArrayProperty>(CS->GetClass(), TEXT("mStoredItems"));
    if (!AP || !AP->Inner)
    {
        return 0;
    }
    FScriptArrayHelper Arr(AP, AP->ContainerPtrToValuePtr<void>(CS));
    FItemAmount* Slot = nullptr;
    int32 Current = 0;
    for (int32 k = 0; k < Arr.Num(); ++k)
    {
        FItemAmount* E = reinterpret_cast<FItemAmount*>(Arr.GetRawPtr(k));
        if (E && E->ItemClass == ItemClass)
        {
            Slot    = E;
            Current = E->Amount;
            break;
        }
    }
    const int32 Limit = CS->GetCentralStorageItemLimit(ItemClass);   // 该类物品的云端上限
    const int32 Add   = FMath::Min(FMath::Max(0, Limit - Current), Num);
    if (Add <= 0)
    {
        return 0;
    }
    if (Slot)
    {
        Slot->Amount += Add;
    }
    else
    {
        Arr.AddValue();
        FItemAmount* Elem = reinterpret_cast<FItemAmount*>(Arr.GetRawPtr(Arr.Num() - 1));
        if (!Elem)
        {
            return 0;
        }
        *Elem = FItemAmount(ItemClass, Add);
    }
 // 让客户端刷新云端数量显示（NetMulticast Reliable；找不到就跳过，数值本身已写进存档字段）
    if (UFunction* Fn = CS->FindFunction(TEXT("Client_ItemAmountUpdatedInCentralStorage")))
    {
        FWTCloudAmountParms P;
        P.ItemClass = ItemClass;
        P.NewAmount = Current + Add;
        CS->ProcessEvent(Fn, &P);
    }
    WT_WARNF(TEXT("[wt-refund] cloud topped up: %s +%d (now %d / limit %d)."),
             *ItemClass->GetName(), Add, Current + Add, Limit);
    return Add;
}

/** ④ 最后一级：脚下生成原版掉落箱（走 SpawnInventoryCrate，箱子类/摆位/装填都由原版做）。 */
static int32 WT_DropItemsIntoFootCrate(UWorld* World, TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num)
{
    if (!World || !ItemClass || Num <= 0)
    {
        return 0;
    }
    AFGPlayerController* PC = Cast<AFGPlayerController>(World->GetFirstPlayerController());
    AFGCharacterPlayer* Char = PC ? Cast<AFGCharacterPlayer>(PC->GetPawn()) : nullptr;
    if (!Char)
    {
        return 0;
    }
    const FVector Loc = Char->GetActorLocation() - FVector(0.0, 0.0, 80.0);
    TArray<FInventoryStack> Items;
    Items.Add(FInventoryStack(Num, ItemClass));
    TArray<AActor*> Ignore;
    Ignore.Add(Char);
    AFGCrate* Crate = nullptr;
    AFGItemPickup_Spawnable::SpawnInventoryCrate(World, Items, Loc, Ignore, Crate, EFGCrateType::CT_DismantleCrate);
    UFGInventoryComponent* CInv = Crate ? Crate->GetInventory() : nullptr;
    if (!CInv)
    {
        return 0;      // 生成失败：留给调用方保留待退（绝不静默丢账）
    }
    const int32 Put = WT_AddItems(CInv, ItemClass, Num);
    WT_WARNF(TEXT("[wt-refund] dropped a crate at player's feet for %s +%d."), *ItemClass->GetName(), Put);
    return Put;
}

/** 级联入口：返回实际落地的数量（< Num 说明连掉落箱都装不下，调用方保留剩余）。 */
static int32 WT_GrantItemsCascade(UWorld* World, UFGInventoryComponent* Inv,
                                  TSubclassOf<UFGItemDescriptor> ItemClass, int32 Num)
{
    if (!World || !ItemClass || Num <= 0)
    {
        return 0;
    }
    int32 Left = Num;
    if (Inv)
    {
        Left -= WT_AddItems(Inv, ItemClass, Left);
    }
    if (Left > 0)
    {
        Left -= WT_AddItemsToMatchingContainers(World, ItemClass, Left);
    }
    if (Left > 0)
    {
        Left -= WT_AddItemsToCloud(World, ItemClass, Left);
    }
    if (Left > 0)
    {
        Left -= WT_DropItemsIntoFootCrate(World, ItemClass, Left);
    }
    if (Left > 0)
    {
        WT_WARNF(TEXT("[wt-refund] still %d x %s unplaced (backpack+containers+cloud+crate all full)."),
                 Left, *ItemClass->GetName());
    }
    return Num - Left;
}

// ---------------------------------------------------------------------------
// 12-06 一次性回收单（Claw_<id>.sfclaw）
//
// 用途：把"多发的"物品从玩家身上收回来，只做一次。用户口径（12-06 晚）：
// 「多余发放的收回，只发对应已研究的实际数量」。
// 文本格式（人可读、可手改）：
//     SFCLAW1
//     /Script/Remote_Factory.WTUpgradePowerShardDescriptor 396
// 扣减顺序：玩家背包 → 同材料集装箱 → 云端。
// **绝不碰建筑内部库存**：机器里塞的超频碎片属于已装机（拆它会让建筑掉档甚至崩），
// 所以收不到的部分直接放过、删单，不追机器里的。
// 文件在就执行，执行完（无论收够没收够）删文件 —— 一次性，不挂 ticker 反复扣。
// ---------------------------------------------------------------------------
static int32 WT_ClawFromBackpack(UFGInventoryComponent* Inv, UClass* Cls, int32 Want)
{
    if (!Inv || !Cls || Want <= 0)
    {
        return 0;
    }
    const TSubclassOf<UFGItemDescriptor> Item(Cls);
    const int32 Have = Inv->GetNumItems(Item);
    const int32 Take = FMath::Min(Have, Want);
    if (Take > 0)
    {
        Inv->Remove(Item, Take);
    }
    return Take;
}

static int32 WT_ClawFromContainers(UWorld* World, UClass* Cls, int32 Want)
{
    if (!World || !Cls || Want <= 0)
    {
        return 0;
    }
    const TSubclassOf<UFGItemDescriptor> Item(Cls);
    TArray<AActor*> Found;
    UGameplayStatics::GetAllActorsOfClass(World, AFGBuildableStorage::StaticClass(), Found);
    int32 Left = Want;
    for (AActor* A : Found)
    {
        if (Left <= 0)
        {
            break;
        }
        AFGBuildableStorage* S = Cast<AFGBuildableStorage>(A);
        UFGInventoryComponent* SInv = S ? S->GetStorageInventory() : nullptr;
        if (!SInv || !IsValid(SInv))
        {
            continue;
        }
        const int32 Have = SInv->GetNumItems(Item);
        if (Have <= 0)
        {
            continue;
        }
        const int32 Take = FMath::Min(Have, Left);
        SInv->Remove(Item, Take);
        Left -= Take;
    }
    return Want - Left;
}

/** 云端（位面存储）扣减：直接改 mStoredItems 并通知客户端刷新，反向操作 WT_AddItemsToCloud。 */
static int32 WT_ClawFromCloud(UWorld* World, UClass* Cls, int32 Want)
{
    if (!World || !Cls || Want <= 0)
    {
        return 0;
    }
    AFGCentralStorageSubsystem* CS = AFGCentralStorageSubsystem::Get(World);
    if (!CS || !CS->IsCentralStorageBuilt())
    {
        return 0;
    }
    FArrayProperty* AP = FindFProperty<FArrayProperty>(CS->GetClass(), TEXT("mStoredItems"));
    if (!AP || !AP->Inner)
    {
        return 0;
    }
    FScriptArrayHelper Arr(AP, AP->ContainerPtrToValuePtr<void>(CS));
    for (int32 k = 0; k < Arr.Num(); ++k)
    {
        FItemAmount* E = reinterpret_cast<FItemAmount*>(Arr.GetRawPtr(k));
        if (!E || E->ItemClass != Cls || E->Amount <= 0)
        {
            continue;
        }
        const int32 Take = FMath::Min(E->Amount, Want);
        E->Amount -= Take;
        if (UFunction* Fn = CS->FindFunction(TEXT("Client_ItemAmountUpdatedInCentralStorage")))
        {
            FWTCloudAmountParms P;
            P.ItemClass = TSubclassOf<UFGItemDescriptor>(Cls);
            P.NewAmount = E->Amount;
            CS->ProcessEvent(Fn, &P);
        }
        WT_WARNF(TEXT("[wt-claw] cloud clawed %d x %s (left %d)."), Take, *Cls->GetName(), E->Amount);
        return Take;
    }
    return 0;
}

static void WT_RunClawFile(UWorld* World)
{
    if (!World)
    {
        return;
    }
    const FString Path = WT_SaveScopedPath(World, TEXT("Claw_"), TEXT(".sfclaw"));
    if (Path.IsEmpty() || !FPaths::FileExists(Path))
    {
        return;
    }
    UFGInventoryComponent* Inv = WT_GetLocalInventory(World);
    if (!Inv)
    {
        return;      // 玩家还没进世界：下一轮
    }
    FString Text;
    if (!FFileHelper::LoadFileToString(Text, *Path))
    {
        return;
    }
    TArray<FString> Lines;
    Text.ParseIntoArrayLines(Lines, /*bCullEmpty=*/true);
    if (Lines.Num() < 1 || !Lines[0].StartsWith(TEXT("SFCLAW1")))
    {
        WT_WARNF(TEXT("[wt-claw] bad magic in %s; ignored."), *Path);
        return;
    }
    int32 Clawed = 0;
    for (int32 i = 1; i < Lines.Num(); ++i)
    {
        const FString Line = Lines[i].TrimStartAndEnd();
        if (Line.IsEmpty() || Line.StartsWith(TEXT("#")))
        {
            continue;
        }
        const int32 Sp = Line.Find(TEXT(" "), ESearchCase::IgnoreCase, ESearchDir::FromEnd);
        if (Sp == INDEX_NONE)
        {
            continue;
        }
        const FString ItemPath = Line.Left(Sp).TrimStartAndEnd();
        const int32 Want = FCString::Atoi(*Line.Mid(Sp + 1));
        UClass* Cls = LoadObject<UClass>(nullptr, *ItemPath);
        if (!Cls || !Cls->IsChildOf(UFGItemDescriptor::StaticClass()) || Want <= 0)
        {
            WT_WARNF(TEXT("[wt-claw] skip line (bad class or amount): %s"), *Line);
            continue;
        }
        int32 Left = Want;
        Left -= WT_ClawFromBackpack(Inv, Cls, Left);
        if (Left > 0)
        {
            Left -= WT_ClawFromContainers(World, Cls, Left);
        }
        if (Left > 0)
        {
            Left -= WT_ClawFromCloud(World, Cls, Left);
        }
        Clawed += (Want - Left);
        WT_WARNF(TEXT("[wt-claw] %s: wanted %d, clawed %d, left %d (machines are never touched)."),
                 *Cls->GetName(), Want, Want - Left, Left);
    }
    // 一次性：无论收够没收够都删单，避免每轮重扣（差的那部分在机器里/已消费，不追）
    IFileManager::Get().Delete(*Path, /*RequireExists=*/false, /*EvenReadOnly=*/true, /*Quiet=*/true);
    WT_WARNF(TEXT("[wt-claw] one-shot claw done: %d item(s) removed, file consumed."), Clawed);
    WT_NotifyPlayerMessage(World, FString::Printf(
        TEXT("「智能工厂」已收回多发的研究补偿 %d 个（只保留你实际已研究等级应得的数量；建筑里已装机的碎片不动）。"),
        Clawed));
}

// ---------------------------------------------------------------------------
// 12-06 一次性退料单（Refund_<id>.sfrefund）
//
// 用途：修线上误扣 —— 收回判定撞上"领取空窗"，把刚研究完的节点当白送，追扣了整节点成本。
// 文件在就执行，退完删文件；背包满退一部分时文件保留、下轮继续（不丢账）。
// 格式：magic "SFREFUND"(8B) | int32 Count | Count × { int32 PathLen, UTF8 itemPath+'\0', int32 Amount }
// ---------------------------------------------------------------------------
static void WT_RunRefundFile(UWorld* World)
{
    if (!World)
    {
        return;
    }
    const FString DebtPath = WT_DebtSlotPath(World);
    if (DebtPath.IsEmpty())
    {
        return;
    }
    FString Path = DebtPath;
    Path.RemoveFromEnd(TEXT(".sfdebt"));
    Path += TEXT(".sfrefund");
    if (!FPaths::FileExists(Path))
    {
        return;
    }
    UFGInventoryComponent* Inv = WT_GetLocalInventory(World);
    if (!Inv)
    {
        return;      // 玩家还没进世界：下一轮
    }
    TArray<uint8> Buf;
    if (!FFileHelper::LoadFileToArray(Buf, *Path) || Buf.Num() < 16)
    {
        return;
    }
    static const uint8 Magic[8] = { 'S', 'F', 'R', 'E', 'F', 'U', 'N', 'D' };
    if (FMemory::Memcmp(Buf.GetData(), Magic, 8) != 0)
    {
        WT_WARNF(TEXT("[wt-refund] bad magic in %s; ignored."), *Path);
        return;
    }
    int32 Off = 8;
    int32 Count = 0;
    FMemory::Memcpy(&Count, Buf.GetData() + Off, sizeof(Count));
    Off += sizeof(Count);
    if (Count < 0 || Count > 256)
    {
        return;
    }
    int32 Given = 0;
    int32 PendingLeft = 0;
    for (int32 i = 0; i < Count && Off + 4 <= Buf.Num(); ++i)
    {
        int32 Len = 0;
        FMemory::Memcpy(&Len, Buf.GetData() + Off, sizeof(Len));
        Off += sizeof(Len);
        if (Len <= 0 || Off + Len > Buf.Num())
        {
            break;
        }
        const FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Buf.GetData() + Off), Len - 1);
        const FString ItemPath(Conv.Length(), Conv.Get());
        Off += Len;
        int32 Amount = 0;
        if (Off + 4 > Buf.Num())
        {
            break;
        }
        FMemory::Memcpy(&Amount, Buf.GetData() + Off, sizeof(Amount));
        Off += sizeof(Amount);
        UClass* IC = LoadObject<UClass>(nullptr, *ItemPath);
        if (!IC || !IC->IsChildOf(UFGItemDescriptor::StaticClass()) || Amount <= 0)
        {
            continue;
        }
        const int32 Put = WT_GrantItemsCascade(World, Inv, TSubclassOf<UFGItemDescriptor>(IC), Amount);
        Given += Put;
        if (Put < Amount)
        {
            ++PendingLeft;
        }
    }
    if (PendingLeft == 0)
    {
        IFileManager::Get().Delete(*Path, false, true, true);
        WT_WARNF(TEXT("[wt-refund] one-shot refund applied: %d item(s); file removed."), Given);
        if (Given > 0)
        {
            WT_NotifyPlayerMessage(World, FString::Printf(
                TEXT("「智能工厂」误扣补偿：%d 个材料已全部归还（优先塞背包，放不下的进对应材料的集装箱/云端，再放不下会掉在脚下的箱子里）。"),
                Given));
        }
    }
    else
    {
        WT_WARNF(TEXT("[wt-refund] backpack full: %d item(s) refunded, %d entr(ies) pending."), Given, PendingLeft);
    }
}

/** 退料单是否还挂在盘上（背包满时会被保留 ⇒ 需要继续轮询，不能提前停表）。 */
static bool WT_RefundFileExists(UWorld* World)
{
    const FString DebtPath = WT_DebtSlotPath(World);
    if (DebtPath.IsEmpty())
    {
        return false;
    }
    FString Path = DebtPath;
    Path.RemoveFromEnd(TEXT(".sfdebt"));
    Path += TEXT(".sfrefund");
    return FPaths::FileExists(Path);
}

/** 把买断节点写进 mCompletedResearch（MAM 显示已完成 = 免材料 + 免倒计时）。
 *  模板法：复制数组里已有的真实研究记录（原版科技），只改 Schematic 字段，
 *  避免手工构造 FResearchData 里未知字段（FString 引用计数等）导致崩溃。 */
static int32 WT_MarkGiftedCompleted(UWorld* World)
{
    AFGResearchManager* RM = World ? AFGResearchManager::Get(World) : nullptr;
    if (!RM || GWT_ChargedNodes.Num() == 0)
    {
        return 0;
    }
    FArrayProperty* AP = FindFProperty<FArrayProperty>(RM->GetClass(), TEXT("mCompletedResearch"));
    FStructProperty* SP = (AP && AP->Inner) ? CastField<FStructProperty>(AP->Inner) : nullptr;
    if (!AP || !SP)
    {
        WT_WARNF(TEXT("[wt-gift] mCompletedResearch unreadable; nodes stay purchased-only."));
        return 0;
    }
    FClassProperty* CP = nullptr;
    if (FStructProperty* DSP = CastField<FStructProperty>(WT_FindStructMember(SP->Struct, TEXT("ResearchData"))))
    {
        CP = CastField<FClassProperty>(WT_FindStructMember(DSP->Struct, TEXT("Schematic")));
    }
    if (!CP)
    {
        CP = CastField<FClassProperty>(WT_FindStructMember(SP->Struct, TEXT("Schematic")));
    }
    if (!CP)
    {
        WT_WARNF(TEXT("[wt-gift] FResearchData.Schematic not found; nodes stay purchased-only."));
        return 0;
    }
    FScriptArrayHelper A(AP, AP->ContainerPtrToValuePtr<void>(RM));
    if (A.Num() <= 0)
    {
        WT_WARNF(TEXT("[wt-gift] mCompletedResearch empty (no template); nodes stay purchased-only."));
        return 0;
    }
    void* Tmpl = A.GetRawPtr(0);
    int32 Added = 0;
    for (UClass* Cls : GWT_ChargedNodes)
    {
        if (!Cls)
        {
            continue;
        }
        bool bHave = false;
        for (int32 k = 0; k < A.Num(); ++k)
        {
            void* E = A.GetRawPtr(k);
            if (Cast<UClass>(CP->GetObjectPropertyValue(CP->ContainerPtrToValuePtr<void>(E))) == Cls)
            {
                bHave = true;
                break;
            }
        }
        if (bHave)
        {
            continue;
        }
        A.AddValue();                               // 可能 realloc ⇒ 模板指针必须重新取
        void* Elem = A.GetRawPtr(A.Num() - 1);
        SP->CopyCompleteValue(Elem, A.GetRawPtr(0)); // 0 号始终是原始模板元素
        CP->SetObjectPropertyValue(CP->ContainerPtrToValuePtr<void>(Elem), Cls);
        ++Added;
    }
    if (Added > 0)
    {
        WT_WARNF(TEXT("[wt-gift] marked %d node(s) completed in mCompletedResearch."), Added);
    }
    return Added;
}

// 取 mCompletedResearch 里"我们补写进去的节点"（GWT_ChargedNodes ∩ 队列）。
static int32 WT_GetGiftedCompletedIndexes(UWorld* World, TArray<int32>& OutIdx)
{
    OutIdx.Reset();
    AFGResearchManager* RM = World ? AFGResearchManager::Get(World) : nullptr;
    if (!RM || GWT_ChargedNodes.Num() == 0)
    {
        return 0;
    }
    FArrayProperty* AP = FindFProperty<FArrayProperty>(RM->GetClass(), TEXT("mCompletedResearch"));
    FStructProperty* SP = (AP && AP->Inner) ? CastField<FStructProperty>(AP->Inner) : nullptr;
    if (!AP || !SP)
    {
        return 0;
    }
    FClassProperty* CP = nullptr;
    if (FStructProperty* DSP = CastField<FStructProperty>(WT_FindStructMember(SP->Struct, TEXT("ResearchData"))))
    {
        CP = CastField<FClassProperty>(WT_FindStructMember(DSP->Struct, TEXT("Schematic")));
    }
    if (!CP)
    {
        CP = CastField<FClassProperty>(WT_FindStructMember(SP->Struct, TEXT("Schematic")));
    }
    if (!CP)
    {
        return 0;
    }
    FScriptArrayHelper A(AP, AP->ContainerPtrToValuePtr<void>(RM));
    for (int32 k = 0; k < A.Num(); ++k)
    {
        void* E = A.GetRawPtr(k);
        UClass* Cls = Cast<UClass>(CP->GetObjectPropertyValue(CP->ContainerPtrToValuePtr<void>(E)));
        if (Cls && GWT_ChargedNodes.Contains(Cls))
        {
            OutIdx.Add(k);
        }
    }
    return OutIdx.Num();
}

static bool WT_HasGiftedCompletedLeft(UWorld* World)
{
    TArray<int32> Idx;
    return WT_GetGiftedCompletedIndexes(World, Idx) > 0;
}

// ★12-06 晚（用户报"每次打开 MAM 都重复弹出：已完成储能单元 Ⅰ · Lv4 分析"）：
//   mCompletedResearch 是"已完成、待领取"队列 —— 玩家一点确认，游戏就去解析该 schematic 的
//   解锁表发奖励。我们的节点没有解锁表 ⇒ FGSchematic::GetUnlocks 报 `class was nullpeter`，
//   领取流程半途而废 ⇒ **条目留在队列里** ⇒ 每开一次 MAM 又弹一次，死循环。
//   MAM 里"已完成"的显示由 purchased 保证（WT_EnsureUpgradeSchematicsPurchased），
//   完全不需要这条队列 ⇒ 把我们补写进去的条目就地删掉，玩家自己研究完成的条目一条不动。
static int32 WT_PurgeGiftedCompleted(UWorld* World)
{
    TArray<int32> Idx;
    if (WT_GetGiftedCompletedIndexes(World, Idx) <= 0)
    {
        return 0;
    }
    AFGResearchManager* RM = AFGResearchManager::Get(World);
    FArrayProperty* AP = RM ? FindFProperty<FArrayProperty>(RM->GetClass(), TEXT("mCompletedResearch")) : nullptr;
    if (!AP)
    {
        return 0;
    }
    FScriptArrayHelper A(AP, AP->ContainerPtrToValuePtr<void>(RM));
    int32 Removed = 0;
    for (int32 i = Idx.Num() - 1; i >= 0; --i)      // 从后往前删，索引不串位
    {
        if (Idx[i] >= 0 && Idx[i] < A.Num())
        {
            A.RemoveValues(Idx[i], 1);
            ++Removed;
        }
    }
    if (Removed > 0)
    {
        WT_WARNF(TEXT("[wt-gift] purged %d gifted entry(ies) from mCompletedResearch (stop the repeated MAM popup)."), Removed);
    }
    return Removed;
}

/** 用"已实际扣走的材料"按成本从低到高买断节点；跑一次即落盘。 */
static void WT_SettleCharged(UWorld* World)
{
    if (GWT_ChargedSettled || !World)
    {
        return;
    }
 // 必须等存档名绑定、欠账读盘完成，否则"Debt 为空"会被误判成"全扣过了" ⇒ 整树白送。
    const FString Session = WT_DebtSessionName(World);
    if (Session.IsEmpty() || GWT_DebtSlotHandled.IsEmpty() || GWT_DebtSlotHandled != Session)
    {
        return;
    }
    const FString DebtPath = WT_DebtSlotPath(World);
    if (DebtPath.IsEmpty() || !FPaths::FileExists(DebtPath))
    {
        return;      // 从没扣过款 ⇒ 没有已扣部分，全部按正常消费
    }

    struct FWTNodeCost
    {
        UClass*               Cls = nullptr;
        TArray<FItemAmount>   Items;
        int32                 Sum = 0;
    };
    TArray<TSubclassOf<UFGSchematic>> All = WT_GetAllUpgradeResearch();
    TMap<UClass*, int32> Total;
    TArray<FWTNodeCost>  Nodes;
    for (const TSubclassOf<UFGSchematic>& S : All)
    {
        UClass* C = S.Get();
        if (!C)
        {
            continue;
        }
        FWTNodeCost N;
        N.Cls = C;
        for (const FItemAmount& A : UFGSchematic::GetCost(S))
        {
            if (!A.ItemClass || A.Amount <= 0)
            {
                continue;
            }
            Total.FindOrAdd(A.ItemClass) += A.Amount;
            N.Items.Add(A);
            N.Sum += A.Amount;
        }
        if (N.Items.Num() > 0)
        {
            Nodes.Add(N);
        }
    }
    if (Nodes.Num() == 0)
    {
        return;
    }

 // 已扣量 = 应收总额 − 欠账余额（逐物品，负数按 0）
    TMap<UClass*, int32> Paid;
    int32 PaidTotal = 0;
    for (const auto& KV : Total)
    {
        int32 DebtAmt = 0;
        for (const FItemAmount& D : GWT_Debt)
        {
            if (D.ItemClass == KV.Key)
            {
                DebtAmt = D.Amount;
                break;
            }
        }
        const int32 P = KV.Value - DebtAmt;
        if (P > 0)
        {
            Paid.Add(KV.Key, P);
            PaidTotal += P;
        }
    }
    WT_WARNF(TEXT("[wt-gift] settle: total=%d item(s), debt=%d entry(ies), alreadyCharged=%d item(s)."),
             Total.Num(), GWT_Debt.Num(), PaidTotal);

 // 从便宜节点开始买断：整节点成本都能被已扣量覆盖才算数
    Nodes.Sort([](const FWTNodeCost& A, const FWTNodeCost& B) { return A.Sum < B.Sum; });
    for (const FWTNodeCost& N : Nodes)
    {
        bool bCovered = true;
        for (const FItemAmount& A : N.Items)
        {
            const int32* Have = Paid.Find(A.ItemClass);
            if (!Have || *Have < A.Amount)
            {
                bCovered = false;
                break;
            }
        }
        if (!bCovered)
        {
            continue;
        }
        for (const FItemAmount& A : N.Items)
        {
            Paid[A.ItemClass] -= A.Amount;
        }
        GWT_ChargedNodes.Add(N.Cls);
        WT_WARNF(TEXT("[wt-gift]   paid-off node: %s (cost %d item(s))."), *N.Cls->GetName(), N.Sum);
    }

 // ---------------------------------------------------------------------
 // 阶段 B（12-05 五轮）：买断不掉的余量做**部分冲抵**。
 //   用户提问的正是这一档：三列研究各需 3 种材料，实际每列只扣走 1 种 ⇒ 阶段 A 一个都
 //   覆盖不了 ⇒ 三列全部按正常流程付全额 ⇒ 已扣那 1 种被再扣一次（双倍消费）。
 //   这里把剩余余额按材料逐项分配到未被买断的节点（仍按成本升序、余额耗尽即止），
 //   记为"该节点已免掉的材料"——玩家重研时只付差额，已免那部分完成后自动退回背包。
 //   金额守恒：一个材料的余额只会被分配一次，不会同时抵两个节点。
 // ---------------------------------------------------------------------
    int32 PartialNodes = 0;
    int32 PartialItems = 0;
    for (const FWTNodeCost& N : Nodes)
    {
        if (GWT_ChargedNodes.Contains(N.Cls))
        {
            continue;
        }
        TArray<FItemAmount> Off;
        for (const FItemAmount& A : N.Items)
        {
            int32* Have = Paid.Find(A.ItemClass);
            if (!Have || *Have <= 0)
            {
                continue;
            }
            const int32 Use = FMath::Min(*Have, A.Amount);
            if (Use <= 0)
            {
                continue;
            }
            *Have -= Use;
            Off.Add(FItemAmount(A.ItemClass, Use));
            ++PartialItems;
        }
        if (Off.Num() > 0)
        {
            GWT_ChargedAmounts.Add(N.Cls, Off);
            ++PartialNodes;
            WT_WARNF(TEXT("[wt-gift]   partial-fee node: %s (%d item type(s) already charged, rest payable)."),
                     *N.Cls->GetName(), Off.Num());
        }
    }

    GWT_ChargedSettled = true;
    WT_SaveCharged(World);
 // 写进研究记录：MAM 直接显示已完成（免材料、免倒计时）。
    WT_MarkGiftedCompleted(World);

 // 未扣到的部分不再追缴：欠账整体注销（对应节点会按正常流程重新付费）。
    GWT_Debt.Empty();
    GWT_DebtSources.Empty();
    WT_StopDebtTicker();
    WT_SaveDebt(World);

    WT_WARNF(TEXT("[wt-gift] done: %d node(s) fully paid off, %d node(s) partially paid (%d item entry(ies)); debt cleared."),
             GWT_ChargedNodes.Num(), PartialNodes, PartialItems);

 // 12-06：这里只置待办，不直接发提示 —— 该函数常在读档完成之前就跑（INITIALIZATION），
 //   PC/HUD 与 mCompletedResearch 都还没就绪，直接发会丢、直接写会空。
 //   真正的"写完成记录 + 告知玩家"交给 WT_StartGiftHeal 的 1 秒轮询，就绪后再做。
    GWT_GiftAnnouncePending = true;
    GWT_GiftPurchSynced     = false;
    WT_StartGiftHeal(World);
}

// ---------------------------------------------------------------------------
// 部分免单退差额（12-05 五轮）
//
// 口径：一个节点"已被扣走一部分材料"时，它仍然要正常研究（正常时长），但玩家该付的是
// **差额**。原版 MAM 的付费逻辑不在 mod 里，拦不到扣款那一刻，所以改成"完成后补退"：
// 玩家按正常流程付全额 → 本函数把这个节点当初被扣走的那几种材料还回背包。
// 净付出 = 差额，金额与"只付差额"完全等价，且不需要动原版 CDO / ABI。
//
// 三条硬要求：
//   ① 幂等：退完就从 GWT_ChargedAmounts 删条目并落盘，绝不多退一次；
//   ② 不丢：背包满了只能退一部分，剩的留到下一轮（凭证在盘上，退出游戏也不丢）；
//   ③ 可跨档：判定用 mCompletedResearch（SaveGame + 复制同步），不看内存 purchased。
// ---------------------------------------------------------------------------
static bool WT_IsNodeResearched(AFGResearchManager* RM, UClass* Cls)
{
    if (!RM || !Cls)
    {
        return false;
    }
    FArrayProperty* AP = FindFProperty<FArrayProperty>(RM->GetClass(), TEXT("mCompletedResearch"));
    FStructProperty* SP = (AP && AP->Inner) ? CastField<FStructProperty>(AP->Inner) : nullptr;
    const FWTResearchSchematicReader Read = WT_MakeResearchSchematicReader(SP);
    if (!AP || !SP || !Read)
    {
        return false;
    }
    FScriptArrayHelper A(AP, AP->ContainerPtrToValuePtr<void>(RM));
    for (int32 k = 0; k < A.Num(); ++k)
    {
        if (Read(A.GetRawPtr(k)) == Cls)
        {
            return true;
        }
    }
    return false;
}

static void WT_RefundChargedAmounts(UWorld* World)
{
    if (GWT_ChargedAmounts.Num() == 0 || !World)
    {
        return;
    }
    AFGResearchManager* RM = AFGResearchManager::Get(World);
    if (!RM)
    {
        return;
    }
    UFGInventoryComponent* Inv = WT_GetLocalInventory(World);
    if (!Inv)
    {
        return;      // 玩家还没进世界：属于"不丢"那一档，下一轮再来
    }
    int32 RefundedNodes = 0;
    int32 RefundedItems = 0;
    int32 PendingLeft   = 0;
    for (auto It = GWT_ChargedAmounts.CreateIterator(); It; ++It)
    {
        UClass* Cls = It.Key();
        if (!Cls || !WT_IsNodeResearched(RM, Cls))
        {
            continue;      // 还没重新研究：凭证留着
        }
        bool bAllDone = true;
        for (FItemAmount& A : It.Value())
        {
            if (!A.ItemClass || A.Amount <= 0)
            {
                continue;
            }
            const int32 Before = A.Amount;
            A.Amount -= WT_GrantItemsCascade(World, Inv, A.ItemClass, A.Amount);
            RefundedItems += Before - A.Amount;
            if (A.Amount > 0)
            {
                bAllDone = false;
            }
        }
        if (bAllDone)
        {
            WT_WARNF(TEXT("[wt-gift] refunded already-charged materials for re-researched node %s."),
                     *Cls->GetName());
            It.RemoveCurrent();
            ++RefundedNodes;
        }
        else
        {
            ++PendingLeft;
        }
    }
    if (RefundedNodes > 0 || PendingLeft > 0)
    {
        WT_SaveCharged(World);      // 退掉多少立刻落盘：强退/崩溃也不会重退或丢账
    }
    if (RefundedNodes > 0)
    {
        WT_WARNF(TEXT("[wt-gift] partial-fee refund: %d node(s) settled, %d item(s) returned, %d node(s) still paging."),
                 RefundedNodes, RefundedItems, PendingLeft);
        WT_NotifyPlayerMessage(World, FString::Printf(
            TEXT("「智能工厂」研究补偿：已把之前多扣的 %d 个物品全部归还（优先背包，放不下的进对应材料的集装箱/云端，再放不下会掉在脚下的箱子里）。"),
            RefundedItems));
    }
    else if (PendingLeft > 0)
    {
        WT_WARNF(TEXT("[wt-gift] partial-fee refund blocked by full inventory (%d node(s) pending)."), PendingLeft);
    }
}

// ---------------------------------------------------------------------------
// 12-06 补偿落地轮询（1 秒）
//
// 为什么必须有它：结算挂在 WorldModule 的 INITIALIZATION 阶段，那时**存档还没读、
// 玩家控制器还没生成**：
//   · mCompletedResearch 是空数组 ⇒ 7 个"整免"节点写不进去（日志实锤 mCompletedResearch empty）；
//   · GetFirstPlayerController() 为空 ⇒ 提示静默丢弃。
// 而结算标志已置位并落盘 ⇒ 永不重跑 ⇒ 补偿白算，玩家重研那 7 个节点还得全额付费。
//
// 本 ticker 只做三件幂等的事，做完即停表（最多 15 分钟防呆）：
//   ① 等 mCompletedResearch 有模板元素（= 读档完成）后，把整免节点补写进去；
//   ② 全部到位后同步一次 mPurchasedSchematics，树立刻推进、MAM 直接显示已完成；
//   ③ 把"补偿结果"与期间积压的提示，在 HUD 就绪后弹给玩家。
// ---------------------------------------------------------------------------
static bool WT_ResearchArrayReady(UWorld* World)
{
    AFGResearchManager* RM = World ? AFGResearchManager::Get(World) : nullptr;
    if (!RM)
    {
        return false;
    }
    FArrayProperty* AP = FindFProperty<FArrayProperty>(RM->GetClass(), TEXT("mCompletedResearch"));
    if (!AP)
    {
        return false;
    }
    FScriptArrayHelper A(AP, AP->ContainerPtrToValuePtr<void>(RM));
    return A.Num() > 0;      // 空 = 读档未完成（也 = 没有可复制的模板元素）
}

static bool WT_GiftHealTick(float)
{
    UWorld* W = GWT_GiftHealWorld.Get();
    if (!W)
    {
        GWT_GiftHealHandle.Reset();
        return false;
    }
    ++GWT_GiftHealTries;
    if (GWT_GiftHealTries > 900)      // 15 分钟还没就绪：放弃，下次进世界重来
    {
        WT_WARNF(TEXT("[wt-gift] heal gave up after %d tries (%d node(s) left unmarked)."),
                 GWT_GiftHealTries, GWT_ChargedNodes.Num());
        GWT_GiftHealHandle.Reset();
        return false;
    }

    WT_FlushPendingNotify(W);
    WT_RunRefundFile(W);      // 退料单：背包满就下轮继续
    WT_RunClawFile(W);        // 一次性回收单（Claw_*.sfclaw）：收完即删，不反复扣

    AFGResearchManager* RM = AFGResearchManager::Get(W);
    if (!RM)
    {
        return true;      // 研究管理器还没就绪：下一轮
    }

    // ★12-06：补写只做一次（落盘标记 Gift_<id>.sfmarked）。
    //   mCompletedResearch 是"待领取"队列，游戏领取后会清空；旧逻辑每轮"发现没有就补"
    //   ⇒ 每开一次 MAM 就再弹一次"研究完成"，且 GetUnlocks 对空解锁表报 nullpeter。
    //   补过之后就再也不动它：MAM 的"已完成"显示由 purchased（② 补同步）保证。
    if (!GWT_GiftMarkedDone)
    {
        if (!WT_ResearchArrayReady(W))
        {
            return true;      // 读档还没完成（数组空 = 没有模板元素）
        }
        const int32 Added = WT_MarkGiftedCompleted(W);
        if (Added > 0)
        {
            WT_WARNF(TEXT("[wt-gift] late-marked %d node(s) completed (one-shot; flag persisted)."), Added);
        }
        GWT_GiftMarkedDone = true;
        WT_SaveGiftMarked(W);
    }

    // ★12-06 晚：把补写进去的条目就地清掉（幂等，数组里没有就是 0 次操作）。
    //   不清的话每开一次 MAM 就弹一次"分析完成 · 请在科技树中选择新节点"，死循环。
    WT_PurgeGiftedCompleted(W);

    if (!GWT_GiftPurchSynced)
    {
        GWT_GiftPurchSynced = true;
        WT_EnsureUpgradeSchematicsPurchased(W);
    }

    if (GWT_GiftAnnouncePending)
    {
        GWT_GiftAnnouncePending = false;
        const int32 Partial = GWT_ChargedAmounts.Num();
        if (Partial > 0)
        {
            WT_NotifyPlayerMessage(W, FString::Printf(
                TEXT("「智能工厂」研究补偿已生效：%d 个节点已用之前扣掉的材料补为已完成（免材料、免等待）；"
                     "另有 %d 个节点只被扣走部分材料，重新研究时只需付剩余材料，已扣的那部分会在研究完成后自动退回背包。"
                     "未扣到的部分不再追缴。"),
                GWT_ChargedNodes.Num(), Partial));
        }
        else
        {
            WT_NotifyPlayerMessage(W, FString::Printf(
                TEXT("「智能工厂」研究补偿已生效：%d 个节点已用之前扣掉的材料补为已完成（免材料、免等待）；"
                     "其余节点正常研究。未扣到的部分不再追缴。"),
                GWT_ChargedNodes.Num()));
        }
    }

    if (GWT_PendingNotify.Num() == 0 && !WT_RefundFileExists(W) && !WT_HasGiftedCompletedLeft(W))
    {
        GWT_GiftHealHandle.Reset();      // 都做完了（退料单退净、补写条目已清），停表
        return false;
    }
    return true;
}

static void WT_StartGiftHeal(UWorld* World)
{
    if (!World)
    {
        return;
    }
    if (GWT_GiftHealHandle.IsValid() && GWT_GiftHealWorld.Get() == World)
    {
        return;      // 已在跑
    }
    if (GWT_GiftHealHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(GWT_GiftHealHandle);   // 换世界：旧表作废
        GWT_GiftHealHandle.Reset();
    }
    GWT_GiftHealWorld  = World;
    GWT_GiftHealTries  = 0;
    GWT_GiftHealHandle = FTSTicker::GetCoreTicker().AddTicker(
        FTickerDelegate::CreateStatic(&WT_GiftHealTick), 1.0f);
}

static void WT_ClearClawback()
{
    GWT_ClawbackCost.Empty();
    GWT_ClawbackWorld.Reset();
    GWT_ClawbackRevoked = 0;
    GWT_ClawbackTries = 0;
    if (GWT_ClawbackHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(GWT_ClawbackHandle);
        GWT_ClawbackHandle.Reset();
    }
}

static bool WT_ClawbackTick(float)
{
    UWorld* W = GWT_ClawbackWorld.Get();
    if (!W || GWT_ClawbackCost.Num() == 0)
    {
        WT_ClearClawback();
        return false;
    }
    ++GWT_ClawbackTries;

 // 玩家/背包用反射取，避免 ABI 直接读成员（mInventory 是普通 UPROPERTY 不是组件）。
    AFGPlayerController* PC = Cast<AFGPlayerController>(W->GetFirstPlayerController());
    UFGInventoryComponent* Inv = WT_GetLocalInventory(W);

    if (!PC || !Inv)
    {
        if (GWT_ClawbackTries < 40)
        {
            return true;   // 玩家还没进世界，稍后再试
        }
        WT_WARNF(TEXT("[wt-clawback] inventory not ready after %d tries; unlock revoked, cost NOT charged (%d items)."),
                 GWT_ClawbackTries, GWT_ClawbackRevoked);
        WT_NotifyPlayerMessage(W,
            TEXT("「智能工厂」研究进度已清理：收回未付费 / 超出 HUB 里程碑进度的研究。玩家背包未就绪，材料未补扣。"));
        WT_ClearClawback();
        return false;
    }

    TArray<FItemAmount> Debt;
    for (const FItemAmount& A : GWT_ClawbackCost)
    {
        if (!A.ItemClass || A.Amount <= 0)
        {
            continue;
        }
        const int32 Took = WT_TakeItems(Inv, A.ItemClass, A.Amount);
        const int32 Owe = A.Amount - Took;
        if (Owe > 0)
        {
            Debt.Add(FItemAmount(A.ItemClass, Owe));
        }
    }

    const FString CostText = WT_FormatItemAmounts(GWT_ClawbackCost);
    WT_WARNF(TEXT("[wt-clawback] revoked %d wrongly-unlocked research; charged cost: %s; debt: %s"),
             GWT_ClawbackRevoked, *CostText,
             Debt.Num() > 0 ? *WT_FormatItemAmounts(Debt, true) : TEXT("none"));

    if (Debt.Num() > 0)
    {
        WT_StartDebtTicker(W, Debt);
        WT_NotifyPlayerMessage(W, FString::Printf(
            TEXT("「智能工厂」研究进度已清理：共收回 %d 条（未付费 / 超出 HUB 里程碑进度）。应补扣：%s；背包不足，仍欠：%s（获得材料后自动扣还）。"),
            GWT_ClawbackRevoked, *CostText, *WT_FormatItemAmounts(Debt, true)));
    }
    else
    {
        WT_NotifyPlayerMessage(W, FString::Printf(
            TEXT("「智能工厂」研究进度已清理：共收回 %d 条（未付费 / 超出 HUB 里程碑进度）。已从背包补扣材料：%s。"),
            GWT_ClawbackRevoked, *CostText));
    }

    WT_ClearClawback();
    return false;
}

// ---------------------------------------------------------------------------
// 12-05 二轮：研究等级 ↔ HUB 里程碑进度（用户定稿）
//
// 口径：
//   · 白送的（purchased 里有、研究记录里没有 = 从没付过材料）→ **全部收回 + 补扣材料**；
//   · 不符合当前里程碑进度的（等级超过 HUB 层级允许）→ **全部收回**（已付费的也收回）；
//   · 真研究过、且符合进度 → **保留**（玩家花过材料，不能一读档就没收）。
//
// 「最高已购 HUB 层级」不硬编码类名：按 mTechTier 扫全部 EST_Milestone 类，取
// IsSchematicPurchased 的最大 tier（与 HUB/MAM 界面读的是同一个字段）。本模组入口
// 里程碑（URemote_FactoryMilestone，恒定 mTechTier=1）排除，否则「只买了智能工厂
// 里程碑」会被误判成已到 HUB T1 之后的层级。
//
// 层级 → 允许的最高研究等级（设计表 §门禁①：阶段1=T1/T2、2=T3/T4、3=T5/T6、
// 4=T7/T8、5=T9，一律取该阶段**最低**层级）：
//   T1,T2 → Lv4    T3,T4 → Lv8    T5,T6 → Lv12    T7,T8 → Lv16    T9 → Lv20
// ---------------------------------------------------------------------------
static int32 WT_MaxAllowedResearchLevel(UWorld* World)
{
 // 本函数由每秒自愈 ticker 调用，全类遍历 + 逐个 IsSchematicPurchased 有开销 ⇒ 2s 缓存。
 // -1（管理器未就绪 / 类注册异常）也会被缓存 2s，下一轮自动重试。
    static TWeakObjectPtr<UWorld> CachedWorld;
    static double                 CachedAt = -1.0e9;
    static int32                  CachedMax = -1;
    const double Now = FPlatformTime::Seconds();
    if (CachedWorld.Get() == World && (Now - CachedAt) < 2.0)
    {
        return CachedMax;
    }

    int32 Result = -1;
    if (World && World->GetTimeSeconds() >= 20.0)
    {
        if (AFGSchematicManager* SM = AFGSchematicManager::Get(World))
        {
            int32 Highest = INDEX_NONE;
            int32 Scanned = 0;
            for (TObjectIterator<UClass> It; It; ++It)
            {
                UClass* C = *It;
                if (!C || !C->IsChildOf(UFGSchematic::StaticClass())) continue;
                if (C->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists)) continue;
                if (C->IsChildOf(URemote_FactoryMilestone::StaticClass())) continue;   // 本模组里程碑不算 HUB 进度
                if (UFGSchematic::GetType(C) != ESchematicType::EST_Milestone) continue;
                ++Scanned;
                const int32 T = UFGSchematic::GetTechTier(C);
                if (T <= Highest) continue;                 // 已有更高层级，省掉一次 IsSchematicPurchased
                if (SM->IsSchematicPurchased(C))
                {
                    Highest = T;
                }
            }
            if (Scanned > 0)     // Scanned==0 = 类注册异常（不是玩家没买）⇒ 保持 -1 跳过判定，防误清
            {
                if (Highest >= 9)      Result = WT_MaxUpgradeLevel;   // 20
                else if (Highest >= 7) Result = 16;
                else if (Highest >= 5) Result = 12;
                else if (Highest >= 3) Result = 8;
                else                   Result = 4;   // T1/T2；还没买任何原版里程碑也按阶段 1 处理
            }
        }
    }

    CachedWorld = World;
    CachedAt = Now;
    CachedMax = Result;
    return Result;
}

/** 从类名解析研究等级（`WTUpg_Cap_S1_L01` → 1；`WTUpg_FinalPlain_L17` → 17）。 */
static int32 WT_LevelFromResearchClass(UClass* Cls)
{
    if (!Cls)
    {
        return 0;
    }
    const FString Name = Cls->GetName();
    const int32 Pos = Name.Find(TEXT("_L"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
    return (Pos == INDEX_NONE) ? 0 : FCString::Atoi(*Name.Mid(Pos + 2));
}

/** 强校验 + 损坏即重建（对外，供 IsTreeFullyResearched 钩子调用）。 */
// ★★11-26 晚 研究树从代码层自动修（肥鱼方案）
// 根因：WTUpg_* 是 MAM 研究节点(EST_MAM)，研究完写研究树、不进 SchematicManager 的
// purchased 列表；但 L2/L3/L4 的 WT_SchematicPurchasedDep 查的就是 purchased ⇒
// 全解锁存档里 49 个 WTUpg_* 一条都不在 purchased ⇒ 依赖全 false ⇒ 树不推进。
// 修法：把 WT_GetAllUpgradeResearch() 全部补进 mPurchasedSchematics（幂等）。
// 挂在 WT_ValidateAndRepairTree 开头（每秒自愈 ticker 已调用），读档后一秒内自动完成。
// 反射读写 protected 字段，不动 AccessTransformers、不重烤模块。
static bool WT_EnsureUpgradeSchematicsPurchased(UWorld* World)
{
    AFGSchematicManager* SM = World ? AFGSchematicManager::Get(World) : nullptr;
    if (!SM)
    {
        return false;
    }
    FArrayProperty* PP = FindFProperty<FArrayProperty>(SM->GetClass(), TEXT("mPurchasedSchematics"));
    if (!PP)
    {
        return false;
    }

 // 客机不写：purchased 与 mCompletedResearch 都靠复制同步，客机上做"删未完成的 WTUpg_*"
 // 会在复制时序空窗里误删，交给主机修好再复制下来即可。
    if (World->GetNetMode() == NM_Client)
    {
        return false;
    }

 // ★★12-05 修正（黑档：新开局整棵「智能工厂」树全打勾 + 显示"(已完成)"）
 //   旧实现在这里**无条件**把 WT_GetAllUpgradeResearch() 的 56 个 WTUpg_* 全塞进
 //   mPurchasedSchematics（只为了修"全解锁老档树不推进"）。后果：任何新档第一次
 //   进世界就被补满 ⇒ 全部节点判定为已购 ⇒ MAM 里整棵树通关，玩家没作弊也中招。
 //   正解：判据换成 AFGResearchManager::mCompletedResearch（SaveGame+Replicated，
 //   原版 MAM 的完成状态就存这里）。只补真正研究完成的；反过来，purchased 里
 //   存在但研究记录里没有的 WTUpg_*（被旧版污染的老档）就地移除。
 //   注意不能直接调 IsResearchComplete()：SDK 里是空桩（FGResearchManager.cpp:50
 //   返回 bool()），链接进来恒 false，只能反射读字段。
    TSet<UClass*> Completed;
    AFGResearchManager* RM = AFGResearchManager::Get(World);
 // ★ 安全门（12-05 三轮）：管理器未就绪时 Completed 恒空，此时任何 WTUpg_* 都会被判成
 //   "从没付过材料" ⇒ 整棵树枝被收回 + 按成本补扣玩家材料。这是不可恢复的误伤，
 //   所以拿不到管理器就直接放弃本轮（一秒后 ticker 再来），绝不在空集合上做判定。
    if (!RM)
    {
        return false;
    }
    {
 // 判定口径（12-05 用户定稿）：**玩家已花材料的研究才保留** ——
 //   mCompletedResearch    = 已完成（含已完成未领取）
 //   mSavedOngoingResearch = 已付费、正在倒计时（读档会重启）
 //   mOngoingResearch      = 当前正在倒计时（运行时）
 // 三者都是 SaveGame / 复制同步；不在其中一律视为"从没研究过"。
 // 返回 false = 结构口径读不到（SDK 变动），调用方必须整体放弃，否则会误清。
        auto CollectSchematics = [&Completed, RM](const TCHAR* PropName) -> bool
        {
            FArrayProperty* RP = FindFProperty<FArrayProperty>(RM->GetClass(), PropName);
            FStructProperty* SP = (RP && RP->Inner) ? CastField<FStructProperty>(RP->Inner) : nullptr;
            const FWTResearchSchematicReader Read = WT_MakeResearchSchematicReader(SP);
            if (!RP || !SP || !Read)
            {
                return false;
            }
            FScriptArrayHelper RA(RP, RP->ContainerPtrToValuePtr<void>(RM));
            for (int32 k = 0; k < RA.Num(); ++k)
            {
                if (UClass* C = Read(RA.GetRawPtr(k))) { Completed.Add(C); }
            }
            return true;
        };
 // mCompletedResearch 是"付过材料"的主依据；连它都读不到说明反射口径失效 ⇒ 放弃本轮。
        if (!CollectSchematics(TEXT("mCompletedResearch")))
        {
            WT_WARNF(TEXT("[wt-purge] mCompletedResearch unreadable on %s; skip this pass (no revoke)."),
                     *RM->GetClass()->GetName());
            return false;
        }
        CollectSchematics(TEXT("mSavedOngoingResearch"));
        CollectSchematics(TEXT("mOngoingResearch"));
    }

    TSet<UClass*> WTUpgSet;
    for (TSubclassOf<UFGSchematic> C : WT_GetAllUpgradeResearch())
    {
        if (C) { WTUpgSet.Add(C.Get()); }
    }

 // 欠账冲抵（12-05 根治配套）：欠账落盘后必须防止**同一笔材料扣两次** ——
 //   玩家被收回研究后，如果走正常流程重新研究并把材料付了，那笔欠账就该免除；
 //   否则他还得再还一遍，等于双倍收费。
 //   判据：与上一帧的 Completed 快照比较，**新增**的 WTUpg_* 就是"刚付费研究成功"的，
 //   把它对应的成本从 GWT_Debt 里扣掉（整条成本按类结算，不做逐物品精确对冲 ——
 //   成本表按节点固定，处理器更简单且不会漏）。
 //   首次运行只建基线、不冲抵：老档读进来的 Completed 全是历史付费研究，
 //   它们与欠账无关（欠账来自"白送被收回"），不能拿来抵账。
    static bool          GWT_PrevInit = false;
    static TSet<UClass*> GWT_Prev;
    if (GWT_Debt.Num() > 0 && GWT_PrevInit)
    {
        int32 Cleared = 0;
        for (UClass* C : Completed)
        {
            if (!C || GWT_Prev.Contains(C) || !WTUpgSet.Contains(C))
            {
                continue;
            }
 // 只抵"产生这笔欠账"的节点：超进度收回的节点不补扣材料，重新研究它们
 // 不该抵掉别人的欠账。GWT_DebtSources 为空（老格式文件/内存态）时退回旧判据。
            if (GWT_DebtSources.Num() > 0 && !GWT_DebtSources.Contains(C))
            {
                continue;
            }
            for (const FItemAmount& A : UFGSchematic::GetCost(TSubclassOf<UFGSchematic>(C)))
            {
                if (!A.ItemClass || A.Amount <= 0)
                {
                    continue;
                }
                for (FItemAmount& D : GWT_Debt)
                {
                    if (D.ItemClass == A.ItemClass)
                    {
                        D.Amount = FMath::Max(0, D.Amount - A.Amount);
                        break;
                    }
                }
            }
 // ★12-05：碎片补偿也要冲抵。收回时按该级登记额扣过/欠过碎片，玩家重新付费研究并
 //   重新领到补偿后，欠账里这笔必须同步抹掉，否则等于同一份碎片收两次。
            const int32 RepaidShard = WT_GetShardGrantFor(C);
            if (RepaidShard > 0)
            {
                const TSubclassOf<UFGItemDescriptor> ShardClass(UWTUpgradePowerShardDescriptor::StaticClass());
                for (FItemAmount& D : GWT_Debt)
                {
                    if (D.ItemClass == ShardClass)
                    {
                        D.Amount = FMath::Max(0, D.Amount - RepaidShard);
                        break;
                    }
                }
            }
            ++Cleared;
        }
        GWT_Debt.RemoveAll([](const FItemAmount& D) { return !D.ItemClass || D.Amount <= 0; });
        if (Cleared > 0)
        {
            WT_WARNF(TEXT("[wt-debt] %d re-paid research node(s) offset against debt (left=%d entries)."),
                     Cleared, GWT_Debt.Num());
            WT_SaveDebt(World);
        }
    }
 // 快照无条件更新（欠账归零后也要跟上），否则下笔欠账会把历史研究误判成"刚付费"。
    GWT_Prev = Completed;
    GWT_PrevInit = true;

    FScriptArrayHelper Arr(PP, PP->ContainerPtrToValuePtr<void>(SM));

 // 12-06 永久记账：purchased 里有、同时出现在研究记录里（含进行中/进行中已存盘）= 玩家真付过钱。
 //   登记后落盘；此后领取奖励造成的"记录瞬时为空"不会再被判成白送。
    {
        int32 NewPaid = 0;
        for (int32 k = 0; k < Arr.Num(); ++k)
        {
            TSubclassOf<UFGSchematic>* C = reinterpret_cast<TSubclassOf<UFGSchematic>*>(Arr.GetRawPtr(k));
            if (C && *C && WTUpgSet.Contains(C->Get()) && Completed.Contains(C->Get()))
            {
                NewPaid += WT_RecordPaid(C->Get(), true);
            }
        }
        for (UClass* C : GWT_ChargedNodes)
        {
            NewPaid += WT_RecordPaid(C, true);
        }
        if (GWT_PaidDirty)
        {
            WT_SavePaid(World);
        }
        if (NewPaid > 0)
        {
            WT_WARNF(TEXT("[wt-paid] recorded %d node(s) as permanently paid (total %d)."),
                     NewPaid, GWT_PaidNodes.Num());
        }
    }

 // ① 清理（12-05 二轮，用户定稿）：
 //   · 白送的（purchased 有、研究记录里没有 = 从没付过材料）→ 全部收回 + 补扣材料；
 //   · 不符合里程碑进度的（等级 > 当前 HUB 层级允许）→ 全部收回（已付费的也收回）；
 //   · 真研究过 + 符合进度 → **保留**（玩家花过材料，不能一读档就没收）。
 //   早前那版是「整棵树全清」，问题是每次读档都会把玩家正常研究的进度也抹掉、还反复
 //   弹"已全部重置"，所以改成按上面三条逐个判定；Purge 也只删**真正被收回的**那些类，
 //   否则保留下来的研究记录被删掉后，下帧就会变成"白送"而被补扣一次材料。
    TArray<TSubclassOf<UFGSchematic>> Keep;
    TArray<TSubclassOf<UFGSchematic>> RevokedGift;   // 未研究却被白送的（要补扣材料）
    TSet<UClass*>                      RevokedSet;   // 真正被收回的类（Purge 只删这些）
    const int32 AllowedMax = WT_MaxAllowedResearchLevel(World);   // -1 = 未知 ⇒ 跳过超进度判定
 // ★ 超进度判定的稳定期（12-05 三轮）：玩家刚在 HUB 买完里程碑时，purchased 的写入/复制
 //   可能还没到位 ⇒ AllowedMax 短暂偏低 ⇒ 会把"刚合法研究的一级"误判成超进度收掉（不可撤销
 //   地删研究记录）。所以前 60 秒只做"白送收回"，超进度判定等世界稳下来再启用。
 //   白送判定不用这个门槛：它只比 purchased 与本地 SaveGame 的研究记录，与时序无关。
    const bool bTierCheckReady = (World && World->GetTimeSeconds() >= 60.0);
    Keep.Reserve(Arr.Num());
    int32 Removed = 0;
    int32 RemovedGift = 0;
    int32 RemovedOverTier = 0;
 // 12-06 用户定稿：**整体关闭「收回 + 追缴」**（仅保留 ② 的补同步）。
 //   历史污染源是"把 mCompletedResearch 当成已付费凭证"，已在 12-05 永久付费台账里拆掉；
 //   收回已无必要，只会在「领取奖励把记录瞬时清空」「里程碑刚写入导致超进度误判」时误伤玩家，
 //   一旦误伤就会：摘掉 purchased → MAM 格子变空(class was nullpeter) + 追扣全额 + 周期性复发。
 //   关掉后：任何 WTUpg_* 节点一律保留 —— 不收回 purchased、不删研究记录、不补扣、不退碎片。
    if (WT_RevokeEnabled())
    {
    for (int32 k = 0; k < Arr.Num(); ++k)
    {
        TSubclassOf<UFGSchematic>* C = reinterpret_cast<TSubclassOf<UFGSchematic>*>(Arr.GetRawPtr(k));
        if (!C || !*C)
        {
            continue;
        }
        UClass* Cls = C->Get();
        if (WTUpgSet.Contains(Cls))
        {
 // 12-05 四轮：已用扣款买断的节点视同"已付费"，绝不能再被收回（否则免单名单白算）。
            const bool  bPaid     = Completed.Contains(Cls) || GWT_ChargedNodes.Contains(Cls) || GWT_PaidNodes.Contains(Cls);
 // 12-05 五轮：只被追缴了部分材料的节点 —— 收回 purchased 但**绝不补扣**。
 //   它当初已经被扣走了一部分，那部分记在 GWT_ChargedAmounts 里等重研后退还；
 //   这里若按 bPaid=false 走进 RevokedGift 再补扣一遍整节点成本，就是第二次双倍收费，
 //   而且会重新长出欠账 ⇒ 又触发一轮追缴 ⇒ 死循环。所以走"收回但不补扣"这支
 //   （与"超进度收回"同一口径，见下面 ++RemovedOverTier 分支）。
            const bool  bPartPaid = GWT_ChargedAmounts.Contains(Cls);
            const int32 Lv        = WT_LevelFromResearchClass(Cls);
            const bool  bOverTier = (bTierCheckReady && AllowedMax > 0 && Lv > AllowedMax);
            if (bPaid && !bOverTier)
            {
                Keep.Add(*C);          // 真研究 + 符合进度：保留
                continue;
            }
            ++Removed;
            RevokedSet.Add(Cls);
            if (!bPaid && !bPartPaid)
            {
                ++RemovedGift;
                RevokedGift.Add(*C);
            }
            else
            {
                ++RemovedOverTier;
            }
            continue;
        }
        Keep.Add(*C);
    }
    if (Removed > 0)
    {
        Arr.Resize(0);
        for (const TSubclassOf<UFGSchematic>& C : Keep)
        {
            Arr.AddValue();
            *reinterpret_cast<TSubclassOf<UFGSchematic>*>(Arr.GetRawPtr(Arr.Num() - 1)) = C;
        }

 // 研究记录一并清空（只删 WTUpg_*，原版其他树的研究记录一条不动）。
        int32 PurgedCompleted = 0;
        int32 PurgedOngoing = 0;
        {
            // RM 在上面的安全门里已确认非空，直接复用（不再重复 Get，也不遮蔽外层变量）。
            auto Purge = [&RevokedSet](UObject* Owner, const TCHAR* PropName) -> int32
            {
                FArrayProperty* AP = FindFProperty<FArrayProperty>(Owner->GetClass(), PropName);
                FStructProperty* SP = (AP && AP->Inner) ? CastField<FStructProperty>(AP->Inner) : nullptr;
                const FWTResearchSchematicReader Read = WT_MakeResearchSchematicReader(SP);
                if (!AP || !SP || !Read)
                {
                    return 0;
                }
                FScriptArrayHelper A(AP, AP->ContainerPtrToValuePtr<void>(Owner));
                int32 N = 0;
                for (int32 k = A.Num() - 1; k >= 0; --k)
                {
                    UClass* C = Read(A.GetRawPtr(k));
                    if (C && RevokedSet.Contains(C))
                    {
                        A.RemoveValues(k, 1);
                        ++N;
                    }
                }
                return N;
            };
            PurgedCompleted += Purge(RM, TEXT("mCompletedResearch"));
            PurgedOngoing   += Purge(RM, TEXT("mSavedOngoingResearch"));
            PurgedOngoing   += Purge(RM, TEXT("mOngoingResearch"));
        }

 // 补扣研究成本：只算"白送"的部分，交给 ticker 从玩家背包扣（不足记欠账）。
        TArray<FItemAmount> Cost;
        for (const TSubclassOf<UFGSchematic>& Sch : RevokedGift)
        {
 // 记录来源节点：玩家之后重新付费研究它时用来精确冲抵欠账。
            if (UClass* SC = Sch.Get())
            {
                GWT_DebtSources.Add(SC);
            }
            for (const FItemAmount& A : UFGSchematic::GetCost(Sch))
            {
                if (!A.ItemClass || A.Amount <= 0)
                {
                    continue;
                }
                FItemAmount* Found = Cost.FindByPredicate(
                    [&A](const FItemAmount& X) { return X.ItemClass == A.ItemClass; });
                if (Found)
                {
                    Found->Amount += A.Amount;
                }
                else
                {
                    Cost.Add(A);
                }
            }
        }
        // ★12-05 收回配套（用户实测：研究收了，背包里的强化碎片没退）
        //   碎片是"该级研究完成"时按 WT_RegisterShardGrant 发到背包的，研究没了收益就该退。
        //   覆盖全部被收回的节点（白送 + 超进度）：两者都已领过碎片。
        //   并入同一条补扣链（Cost → ticker 从背包扣，不足记欠账并落盘）。
        //   同时清掉"已发放"标记：玩家重新付费研究同一级时能再领到，不会白付材料。
        //   重新研究后欠账里这笔碎片由下面的"新增节点冲抵"抹掉 —— 闭环，不双倍收。
        int32 ShardClawback = 0;
        for (UClass* RevokedCls : RevokedSet)
        {
            const int32 ShardAmt = WT_GetShardGrantFor(RevokedCls);
            if (ShardAmt > 0)
            {
                ShardClawback += ShardAmt;
                WT_ResetShardGrantFor(RevokedCls);
            }
        }
        if (ShardClawback > 0)
        {
            const TSubclassOf<UFGItemDescriptor> ShardClass(UWTUpgradePowerShardDescriptor::StaticClass());
            FItemAmount* FoundShard = Cost.FindByPredicate(
                [&ShardClass](const FItemAmount& X) { return X.ItemClass == ShardClass; });
            if (FoundShard)
            {
                FoundShard->Amount += ShardClawback;
            }
            else
            {
                Cost.Add(FItemAmount(ShardClass, ShardClawback));
            }
        }

        GWT_ClawbackCost = Cost;
        GWT_ClawbackWorld = World;
        GWT_ClawbackRevoked = Removed;
        GWT_ClawbackTries = 0;
        if (GWT_ClawbackHandle.IsValid())
        {
            FTSTicker::GetCoreTicker().RemoveTicker(GWT_ClawbackHandle);
        }
        GWT_ClawbackHandle = FTSTicker::GetCoreTicker().AddTicker(
            FTickerDelegate::CreateStatic(&WT_ClawbackTick), 0.5f);

        WT_WARNF(TEXT("[wt-purge] revoked %d WTUpg_* (gift=%d, over-tier=%d; allowedMaxLv=%d); "
                      "purged completed=%d, ongoing=%d; gift cost=%d entries."),
                 Removed, RemovedGift, RemovedOverTier, AllowedMax,
                 PurgedCompleted, PurgedOngoing, Cost.Num());
    }
    }   // if (WT_RevokeEnabled())

 // ② 补：真正研究完成但还没进 purchased 的（正常游戏每完成一级研究后由 ticker 补一次）。
    TSet<TSubclassOf<UFGSchematic>> Have;
    for (int32 k = 0; k < Arr.Num(); ++k)
    {
        TSubclassOf<UFGSchematic>* C = reinterpret_cast<TSubclassOf<UFGSchematic>*>(Arr.GetRawPtr(k));
        if (C && *C) { Have.Add(*C); }
    }
    int32 Added = 0;
    for (TSubclassOf<UFGSchematic> C : WT_GetAllUpgradeResearch())
    {
        if (!C || Have.Contains(C)) { continue; }
        if (!Completed.Contains(C.Get()) && !GWT_ChargedNodes.Contains(C.Get())) { continue; }   // 没研究过、也没买断的一律不发
 // ② 也不能把"超进度"的补回来：① 刚把它们收掉，这里再补等于白收（还每帧来回抖）。
        if (AllowedMax > 0 && WT_LevelFromResearchClass(C.Get()) > AllowedMax) { continue; }
        Arr.AddValue();
        *reinterpret_cast<TSubclassOf<UFGSchematic>*>(Arr.GetRawPtr(Arr.Num() - 1)) = C;
        Have.Add(C);
        ++Added;
    }
    if (Added > 0 || Removed > 0)
    {
        WT_WARNF(TEXT("[wt-autopurchase] synced WTUpg_* with research record: added %d, removed %d "
                      "(completed-research=%d, purchased total %d)."),
                 Added, Removed, Completed.Num(), Arr.Num());
    }
    return (Added > 0 || Removed > 0);
}

void WT_ValidateAndRepairTree(UWorld* World)
{
 // 欠账持久化：换档/首次进世界时从盘上读回未还清的部分（关游戏不能赖账）。
    WT_SyncDebtPersistence(World);
 // 12-05 四轮：用"已扣走的材料"买断节点（免单免时长），未扣部分注销不再追缴。
    WT_SettleCharged(World);
 // 12-06：已经结算过（GWT_ChargedSettled=true）的存档也要过一遍落地轮询 ——
 //   上次结算若发生在读档之前，整免节点没写进 mCompletedResearch、提示也没发出去，
 //   靠这条路径在读档完成后补写 + 补发（幂等，做完即停表）。
    if (GWT_ChargedNodes.Num() > 0 || WT_RefundFileExists(World))
    {
        WT_StartGiftHeal(World);      // 读档后落地：补写完成记录 / 补发提示 / 执行退料单
    }
 // 12-06：有一次性退料单就执行（误扣补偿），退完自动删文件。
    WT_RunRefundFile(World);

 // 12-05 五轮：部分免单节点的差额退还（3 秒一轮，背包满就下轮再来；凭证在盘上不丢）。
    {
        static TWeakObjectPtr<UWorld> RefundWorld;
        static double                 RefundNextTime = 0.0;
        if (World && (!RefundWorld.IsValid() || RefundWorld.Get() != World))
        {
            RefundWorld     = World;
            RefundNextTime  = 0.0;      // 换档/重进世界：立刻检查一次
        }
        const double NowT = World ? World->GetTimeSeconds() : 0.0;
        if (World && NowT >= RefundNextTime)
        {
            RefundNextTime = NowT + 3.0;
            WT_RefundChargedAmounts(World);
        }
    }

 // ★★自动补 purchased：必须在树推进/依赖判定之前跑，否则首帧依赖仍全 false。
 // 返回值 = 列表有增删（新档 0 条 / 被旧版污染的老档会 remove）。有变化就必须重置
 // WT_Blocks 的 Current 并按新 purchased 重推，否则内存里已推进到 L4 的 block 不会回退，
 // 玩家不重启游戏就看不到树恢复。
    const bool bPurchChanged = WT_EnsureUpgradeSchematicsPurchased(World);

 // 第一道闸门：廉价存活校验（悬空/已释放节点，IsValidLowLevelFast 拦得住）。
    bool bCorrupt = WT_TreeIsCorrupt();
 // 第二道闸门：节点都"活着"但仍可能存在"mNodeDataStruct 字段损坏"的节点
 // （活着但字段野指针，普通校验拦不住，调 GetNodeSchematic 直接 AV）。
 // 用 SEH 安全探测，命中即视为需重建。
    bool bUnsafe = !bCorrupt && !WT_MergedTreeNodesSafe();

    if (bCorrupt || bUnsafe || bPurchChanged)
    {
        WT_WARNF(TEXT("[wt-repair] merged tree %s -> rebuilding to clear bad node."),
                 bCorrupt ? TEXT("corrupt/dead nodes detected")
                          : (bUnsafe ? TEXT("passed alive-check but SEH probe failed")
                                     : TEXT("purchased list resynced with research record")));
        WT_RebuildMergedTree(World);
 // 重建后立刻按已购状态推进到正确等级（不递归进本函数，避免重复自检开销）。
        const AFGSchematicManager* SM = World ? AFGSchematicManager::Get(World) : nullptr;
        if (SM)
        {
            for (FWTResearchBlock& B : WT_Blocks())
            {
                while (B.Current + 1 < B.Levels.Num())
                {
                    UClass* Cur = B.Schematics.IsValidIndex(B.Current) ? B.Schematics[B.Current] : nullptr;
                    if (!Cur || !SM->IsSchematicPurchased(Cur))
                    {
                        break;
                    }
                    ++B.Current;
                }
            }
            TArray<UFGResearchTreeNode*> NewNodes = WT_BuildLiveNodes(World);
            UFGResearchTree::SetNodes(WT_GetTreeClass(), NewNodes);
            if (UWTResearchTreeBase* MCDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject()))
            {
                MCDO->EnsureUnlockDependencies();
            }
            WT_WARNF(TEXT("[wt-repair] tree rebuilt + advanced -> %d live nodes."), NewNodes.Num());
        }
    }

 // ★12-05 收回配套（用户实测：电池蓄电量 / 云端容量 收了研究却还是旧值）
 //   已放置的升级建筑不会自己回退：电池容量是运行时写的 float、云端站容量是库存格数，
 //   都只在 BeginPlay 或"研究推进脉冲"里重算。研究被**收回**时没有任何脉冲会来，
 //   只能在这里补一次立即刷新（WT_RefreshResearchedUpgrades 走一遍电池/云端/加速器）。
 //   远处未加载的建筑由各自 BeginPlay 按当前等级重算，天然覆盖。
    if (bPurchChanged)
    {
        WT_RefreshResearchedUpgrades(World);
    }

 // 回归修复开 MAM 研究树显示空白 / "研究树没了"）
 // 引擎在注册后会重初始化树 CDO，清空 mUnlockDependencies；原版 BPW_MAMTree_ListButtonInfo
 // SetContent 第一行就 GetUnlockDependencies()[0]，数组空 ⇒ 蓝图抛越界、后续绑定全中断 ⇒
 // 方块只剩空壳、整棵看起来"没了"。
 // 旧逻辑只在节点损坏时才武装依赖；节点活着、依赖却被清空时漏掉了 ⇒ 依赖持续为空。
 // 依赖非空与否必须和节点存活解耦：无论节点是否损坏，只要依赖为空就重新武装。
 // EnsureUnlockDependencies 自身幂等（非空即返回），每次调用零额外开销；本函数随
 // 二次修复MAM 树只剩 LV1、其余全消失）
 // 第一版只在树损坏/不安全才重算 mNodes，健康树 mNodes 永远是 ConfigureMergedTree 用
 // （可能为空）的 SchematicMgr 算出的结果 ⇒ 空管理器下只有 Stage1 进图、且永不再刷新。
 // 本段已改为**无条件**按真实已购状态重算 mNodes；但真正让后续阶段 / 末段出现的根因在
 // WT_BuildLiveNodes：此前它用 WT_IsBlockUnlocked 预先过滤，导致未解锁的方块根本不进 mNodes，
 // MAM 无从显示 ⇒ 整棵树只剩 Stage1 那一排。
 // 正确做法（与原版 MAM 一致）：mNodes 永远包含**全部 14 个方块**的当前级节点，可见性完全交给
 // 揭示链（UnhiddenBy / NodesToUnhide，ConfigureMergedTree 已按节点级写好）——根块初始可见，
 // 后续阶段须前置块购满 LV4 才由揭示链显形，末段须任一轨 Lv16。这同时保留未购前置不露面的约束，
 // 且不会复发 前坐标级揭示误判提前露面的问题（揭示链已是节点级）。
    if (const AFGSchematicManager* SM = World ? AFGSchematicManager::Get(World) : nullptr)
    {
        TArray<UFGResearchTreeNode*> NewNodes = WT_BuildLiveNodes(World);
        UFGResearchTree::SetNodes(WT_GetTreeClass(), NewNodes);
    }

 // IsTreeFullyResearched 钩子在MAM 每次读树时调用，故能卡在渲染前把依赖补回。
    if (UWTResearchTreeBase* CDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject()))
    {
        CDO->EnsureUnlockDependencies();
    }

 // 里程碑阶段门禁的延迟补挂（Apply 期原版里程碑蓝图类可能还没注册完）。
    WT_EnsureMilestoneGates();
}

// ---------------------------------------------------------------------------
// 可见性架构（对照只剩一排）
// 可见性**完全由揭示链驱动**（UnhiddenBy / NodesToUnhide，ConfigureMergedTree 已按节点级写好），
// 与原版 MAM 一致——mNodes 包含全部 14 个方块，根块（UnhiddenBy 空）初始可见，后续阶段须前置块
// 购满 LV4 才显形，末段须任一轨 Lv16。
// 因此 WT_BuildLiveNodes 不再做任何解锁过滤（旧版 WT_IsBlockUnlocked 过滤把未解锁方块挡在
// mNodes 之外，正是只剩 Stage1 一排的根因），只做存活校验后把每个方块的当前级节点加入 mNodes。
// 曾把可见性改成 mNodes 成员资格驱动，那是坐标级揭示误判的临时绕过；揭示链已修成节点级，
// 故恢复 vanilla 的mNodes 全量 + 揭示链控制显隐做法。研究顺序仍由 mSchematicDependencies 强制。
// ---------------------------------------------------------------------------

// 构建研究树 mNodes：包含**全部方块**的当前级节点（可见性由揭示链控制，不在此过滤）。
// 买完一级由调用方（WT_AdvanceResearchBlocks）先把 B.Current 推进到下一级，这里只负责
// 成员资格（全部方块）+ 存活校验。揭示链（UnhiddenBy/NodesToUnhide）决定每个节点何时显形。
static TArray<UFGResearchTreeNode*> WT_BuildLiveNodes(UWorld* World)
{
    TArray<UFGResearchTreeNode*> Out;
    Out.Reserve(WT_Blocks().Num());
 // 1.1.x 末段二选一互斥：玩家一旦购了某条 Lv17（WT_GetFinalRoute 非 None），
 // 另一条路线的全部方块**不进 mNodes** ⇒ 原版 MAM 图上直接不显示、点不到（比只锁依赖更彻底）。
 // 未选（None）时两条都保留，供玩家二选一。
    const EWTFinalRoute Chosen = World ? WT_GetFinalRoute(World) : EWTFinalRoute::None;
    for (const FWTResearchBlock& B : WT_Blocks())
    {
        if (B.bFinal && Chosen != EWTFinalRoute::None && B.Route != Chosen)
        {
            continue;   // 另一条末段路线：整条隐藏
        }
        if (B.Levels.IsValidIndex(B.Current) && WT_IsNodeAlive(B.Levels[B.Current]))
        {
            Out.Add(B.Levels[B.Current]);
        }
    }
    return Out;
}

// ---------------------------------------------------------------------------
// #44：研究完成即自动显示下一级（无需手动关闭重开 MAM）。
// 机制见 URemoteFactoryResearchRefresh::HandleResearchStateChanged
// 订阅 AFGResearchManager::OnResearchStateChanged（动态委托，必须用 UFUNCTION），
// 研究状态一变就同步调用 WT_AdvanceResearchBlocks 把 mNodes 推进到下一级；
// 由于我们的处理器在 MAM 自身处理器【之前】注册，MAM 重读树时拿到的已是更新后的 mNodes
// ⇒ LV2 立刻出现，玩家无感知延迟。
// ---------------------------------------------------------------------------
void WT_AdvanceResearchBlocks(UWorld* World)
{
 // 崩溃根治：每次推进前先自愈。若 mNodes 里混进了悬空节点
 // （释放后复用、IsValid 漏判），先整树重建再推进，保证本函数写回 mNodes 的永远有效。
 // 用 bReentrant 防重入（本函数推进时不该再触发一次完整自检）。
    static bool bReentrant = false;
    if (!bReentrant)
    {
        bReentrant = true;
        if (WT_TreeIsCorrupt())
        {
            WT_RebuildMergedTree(World);
        }
        bReentrant = false;
    }

    const AFGSchematicManager* SM = World ? AFGSchematicManager::Get(World) : nullptr;
    if (!SM)
    {
        return;
    }

 // 回归修复：依赖非空与节点推进解耦，每次推进路径都确保武装（详见 WT_ValidateAndRepairTree 注释）。
 // EnsureUnlockDependencies 幂等，非空即返回，此处常驻调用零额外开销。
    if (UWTResearchTreeBase* CDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject()))
    {
        CDO->EnsureUnlockDependencies();
    }

    bool bDirty = false;
    for (FWTResearchBlock& B : WT_Blocks())
    {
        while (B.Current + 1 < B.Levels.Num())
        {
            UClass* Cur = B.Schematics.IsValidIndex(B.Current) ? B.Schematics[B.Current] : nullptr;
            if (!Cur || !SM->IsSchematicPurchased(Cur))
            {
                break;
            }
            ++B.Current;
            bDirty = true;
        }
    }
    if (!bDirty)
    {
        return;
    }

    TArray<UFGResearchTreeNode*> NewNodes = WT_BuildLiveNodes(World);
    UFGResearchTree::SetNodes(WT_GetTreeClass(), NewNodes);
 // 崩溃修复：CDO 重初始化会清空 mUnlockDependencies，令整棵树被判 Locked / 列表读 [0] 越界。
 // 每次推进后重新武装恒真依赖，确保 MAM 列表按钮读 [0] 永不越界、树恒解锁。
    if (UWTResearchTreeBase* CDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject()))
    {
        CDO->EnsureUnlockDependencies();
    }
    WT_WARNF(TEXT("[wt-block] advanced -> tree now exposes %d nodes (1 per block)."), NewNodes.Num());
}

// ---------------------------------------------------------------------------
// #44：研究完成即时推进（落地实现，对应 Remote_FactoryResearchTree.h 的
// URemoteFactoryResearchRefresh）。机制见头文件注释：订阅 OnResearchStateChanged /
// OnResearchCompleted，在研究完成的那个 tick 预先推进合并树 + 刷新已放置升级建筑，
// 使 MAM 重读树时拿到已推进的 mNodes（无需重开面板）。
// ---------------------------------------------------------------------------
static UWorld* WT_GetGameWorldFromContexts()
{
    if (GEngine)
    {
        for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
        {
            if (UWorld* W = Ctx.World())
            {
                if (W->IsGameWorld())
                {
                    return W;
                }
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// LV16/LV17 研究里程碑提示
// 在研究完成回调里给玩家弹一行文字通知（UFGGameUI::ShowTextNotification），告知
// · 三轨 Lv16 全完成 → 下一步 Lv17 强化路线需二选一；
// · Lv17 选定了哪条路线（常规 / 强化碎片），另一条已永久锁定。
// 用文件静态 bool 保证每类提示整局只弹一次（研究不可逆，无需重复打扰）。
// 回调本身在客户端跑（直接改本地 MAM 树），故本地 GameUI 一定可用。
// ---------------------------------------------------------------------------
static void WT_NotifyResearchMilestone(UWorld* W)
{
    if (!W || !W->IsGameWorld())
    {
        return;
    }
    AFGSchematicManager* SM = AFGSchematicManager::Get(W);
    if (!SM)
    {
        return;
    }

    static bool bNotifiedLV16 = false;
    static bool bNotifiedLV17 = false;

    auto Show = [&](const FText& Msg)
    {
        if (APlayerController* PC = W->GetFirstPlayerController())
        {
            if (AFGPlayerController* FPC = Cast<AFGPlayerController>(PC))
            {
                if (UFGGameUI* UI = FPC->GetGameUI())
                {
                    UI->ShowTextNotification(Msg);
                }
            }
        }
    };

 // —— LV16 完成提示：三轨（0/1/2）Stage4 Lv4 全部已购 ——
    if (!bNotifiedLV16)
    {
        bool bAllLV16 = true;
        for (int32 ti = 0; ti < 3; ++ti)
        {
            UFGResearchTreeNode* N = WT_FindLevelNode(ti, 4, 4);
            if (!N)
            {
                bAllLV16 = false;
                break;
            }
            UClass* Sch = N->GetNodeSchematic();
            if (!Sch || !SM->IsSchematicPurchased(Sch))
            {
                bAllLV16 = false;
                break;
            }
        }
        if (bAllLV16)
        {
            Show(FText::FromString(
                TEXT("【智能仓储研究】三轨 Lv16 已全部研究完成！下一步进入 Lv17 强化路线，需二选一：常规路线 / 强化碎片路线。")));
            bNotifiedLV16 = true;
        }
    }

 // —— LV17 决策提示：某末段块（bFinal）的 Lv17 已购，报出所选路线、锁定另一条 ——
    if (!bNotifiedLV17)
    {
        for (const FWTResearchBlock& B : WT_Blocks())
        {
            if (!B.bFinal || B.Levels.Num() == 0)
            {
                continue;
            }
            UFGResearchTreeNode* N = B.Levels[0];   // Lv17 节点
            if (!N)
            {
                continue;
            }
            UClass* Sch = N->GetNodeSchematic();
            if (Sch && SM->IsSchematicPurchased(Sch))
            {
                const FString RouteName = (B.Route == EWTFinalRoute::Boost)
                    ? TEXT("强化碎片路线")
                    : TEXT("常规路线");
                const FString Msg = FString::Printf(
                    TEXT("【智能仓储研究】已选择 %s（Lv17）。另一条强化路线已永久锁定。"), *RouteName);
                Show(FText::FromString(Msg));
                bNotifiedLV17 = true;
                break;
            }
        }
    }
}

void URemoteFactoryResearchRefresh::HandleResearchStateChanged(EResearchState State)
{
 // 只在研究结束（完成/取消）时推进；研究进行中（ERS_Researching）推进无意义且徒增开销。
    if (State != EResearchState::ERS_NotResearching)
    {
        return;
    }
    UWorld* W = WT_GetGameWorldFromContexts();
    if (!W)
    {
        return;
    }
 // 先自愈（#47 崩溃闸门），再推进下一级（#44 即时显示），最后刷新已放置升级建筑的实际容量。
    WT_ValidateAndRepairTree(W);
    WT_AdvanceResearchBlocks(W);
    WT_RefreshResearchedUpgrades(W);
    WT_GivePendingShardCompensation(W, nullptr);   // 研究完成即把强化碎片显式发到背包（兜底补发）
    WT_NotifyResearchMilestone(W);                 // LV16/LV17 里程碑提示
    WT_WARNF(TEXT("[wt-refresh-44] research completed -> advanced merged tree + refreshed placed upgrades."));
}

void URemoteFactoryResearchRefresh::HandleResearchCompleted(TSubclassOf<UFGSchematic> Schematic)
{
    UWorld* W = WT_GetGameWorldFromContexts();
    if (!W)
    {
        return;
    }
    WT_ValidateAndRepairTree(W);
    WT_AdvanceResearchBlocks(W);
    WT_RefreshResearchedUpgrades(W);
 // 修复 LV1 错位：把刚研究完的 schematic 直接传进去，绕过 IsSchematicPurchased 时序窗口。
    WT_GivePendingShardCompensation(W, Schematic ? Schematic.Get() : nullptr);
    WT_NotifyResearchMilestone(W);                 // LV16/LV17 里程碑提示
    WT_WARNF(TEXT("[wt-refresh-44] research completed(%s) -> advanced merged tree + refreshed placed upgrades."),
             Schematic ? *Schematic->GetName() : TEXT("?"));
}

// ---------------------------------------------------------------------------
// Tile（方块）构造
// 一个方块= 同一坐标上的 4 个 schematic（Lv1~Lv4），靠 NodesToUnhide 逐级揭示，
// 肉眼看到的就是同一个方块被研究了 4 次 —— 见 WT_MAM_研究树结构图.svg。
// 返回该方块的最后一个节点（供下一阶段 / 末段挂 UnhiddenBy）。
// ---------------------------------------------------------------------------
static UFGResearchTreeNode* WT_MakeTile(
    UObject* Outer,
    const EWTUpgradeTrack Track,
    int32 Stage, int32 CoordX, int32 CoordY,
    UFGResearchTreeNode* ParentOfFirst,
    TArray<TObjectPtr<UFGResearchTreeNode>>& OutNodes)
{
    UFGResearchTreeNode* FirstOfTile = nullptr;
    UFGResearchTreeNode* PrevLevel   = nullptr;

    FWTResearchBlock Block;
    Block.CoordX    = CoordX;
    Block.CoordY    = CoordY;
    Block.Track     = (int32)Track;
    Block.BaseLevel = (Stage - 1) * 4 + 1;

    for (int32 k = 1; k <= 4; ++k)
    {
        const int32 L = (Stage - 1) * 4 + k;
        UFGResearchTreeNode* Node = NewObject<UFGResearchTreeNode>(Outer, GetWTNodeClass());
        if (!Node)
        {
 // 自检加固：GetWTNodeClass() 保证非空（末位回退到 UWTResearchTreeNode
 // 原生类），所以这里实际不会触发；但下一行就是 AddToRoot() 解引用，补一道守卫让
 // 分配失败表现为少一个节点而不是进程崩溃。
            WT_WARNF(TEXT("[research-tree] node allocation failed for L=%d; stage incomplete."), L);
            continue;
        }
 // ROOT-PIN: MAM 在 populate 时从树 CDO 的 mNodes 读节点；不钉住可能被 GC 掉。
        Node->AddToRoot();

 // （第三次修正）：**4 级都挂同一份 Parents**。
 // 之前只有 Lv1 挂（怕"同坐标自环"），但覆盖式推进后 mNodes 里换成了 Lv2 ⇒
 // Lv2 没有 Parents ⇒ 买完一级图上那条连线就断了，节点变成孤岛。
 // 自环恐惧其实不成立：Parents 指向的是**上一个方块的坐标**（Stage-1 那格），
 // 与本方块坐标不同；真正会自环的是 `UnhiddenBy`（指向下一个同级），我们压根没写它。
        TArray<FWTLinkTarget> Parents;
        if (ParentOfFirst)
        {
            Parents.Add(WT_MakeLink(ParentOfFirst));
        }

 // 回到定稿结构：**一个方块 = 一个坐标**，块内 4 级共用这一个坐标，
 // 但**不会同时进图**（见下面的 block 登记 + WT_AdvanceResearchBlocks）。
 // 硬约束（本轮实证）：`Parents`/`UnhiddenBy`/`NodesToUnhide` 的元素是 **IntVector2D 格点**，
 // 原版 11 节点 11 唯一坐标、零重复 ⇒ **整张图按坐标索引，同一坐标不能并存两个节点**。
 // 所以同一坐标连买 4 次只能靠买完一级就把该坐标的节点换成下一级来实现。
        WT_WriteNodeData(Node, WT_ResearchClassFor(Track, L), CoordX, CoordY, Parents);

 // 块内不再建揭示链：本级与下一级坐标相同，`UnhiddenBy` 写进自己那个坐标就是**自环**
 // （旧版症状：节点永远不显形）。块内推进改由 WT_AdvanceResearchBlocks 负责。

        Block.Levels.Add(Node);
        Block.Schematics.Add(WT_ResearchClassFor(Track, L));

 // 只有本块**当前这一级**才进图的 mNodes（定稿：买完 Lv1 后 Lv2 覆盖 Lv1）。
 // 初始全部只暴露 Lv1；买完后由 WT_AdvanceResearchBlocks 把该坐标换成 Lv2，依此类推。
        if (k == 1)
        {
            OutNodes.Add(Node);
            FirstOfTile = Node;
        }
        PrevLevel = Node;
    }

    if (Block.Levels.Num() > 0)
    {
        WT_Blocks().Add(Block);
    }
 // 返回本级方块的代表节点（坐标即该方块坐标，供下一阶段挂 Parents）
    return FirstOfTile ? FirstOfTile : PrevLevel;
}

/** 末段一个方块（Lv17~20）：坐标为 (2,4) 常规 / (4,4) 碎片（ 由 Y=5 挪回原高度 Y=4；两块横向并排、图标区分见 WT_IconSpecFor），父节点 = 就近双轨末级。 */
static UFGResearchTreeNode* WT_MakeFinalTile(
    UObject* Outer, EWTFinalRoute Route, int32 CoordY,
    const TArray<FWTLinkTarget>& ConvergingParents,
    TArray<TObjectPtr<UFGResearchTreeNode>>& OutNodes,
    UFGResearchTreeNode** OutFirstLevel = nullptr,
    int32 CoordX = 4)
{
    UFGResearchTreeNode* PrevLevel  = nullptr;
    UFGResearchTreeNode* FirstLevel = nullptr;

    FWTResearchBlock Block;
    Block.CoordX    = CoordX;
    Block.CoordY    = CoordY;
    Block.Track     = -1;
    Block.bFinal    = true;
    Block.Route     = Route;
    Block.BaseLevel = WT_FinalMinLevel;

    for (int32 L = WT_FinalMinLevel; L <= WT_MaxUpgradeLevel; ++L)
    {
        UFGResearchTreeNode* Node = NewObject<UFGResearchTreeNode>(Outer, GetWTNodeClass());
        if (!Node)
        {
 // 自检加固：同上一处，补判空避免 AddToRoot() 裸解引用。
            WT_WARNF(TEXT("[research-tree] final-route node allocation failed for L=%d."), L);
            continue;
        }
        Node->AddToRoot();

 // 同 WT_MakeTile：末段 4 级也都挂同一份 ConvergingParents，
 // 否则 Lv18~20 覆盖上来后连线会断（自环不成立，理由见 WT_MakeTile 处注释）。
        WT_WriteNodeData(Node, WT_FinalResearchClassFor(Route, L), CoordX, CoordY, ConvergingParents);

        Block.Levels.Add(Node);
        Block.Schematics.Add(WT_FinalResearchClassFor(Route, L));

        if (L == WT_FinalMinLevel)
        {
            OutNodes.Add(Node);
            FirstLevel = Node;
        }
        PrevLevel = Node;
    }

    if (Block.Levels.Num() > 0)
    {
        WT_Blocks().Add(Block);
    }
    if (OutFirstLevel)
    {
        *OutFirstLevel = FirstLevel;
    }
    return FirstLevel ? FirstLevel : PrevLevel;
}

// ---------------------------------------------------------------------------
// 三轨合并 + 14 方块布局（ ；按设计图回退为 2 条末段路线
// 常规 / 碎片，无汇合；坐标口径见 WT_MAM_研究树结构图.svg）
//
// 坐标（列=X、行=Y，与结构图一致；三轨列间距 2，末段两块落在列间空隙、同排并排）
// X=1 X=2 X=3 X=4 X=5
// Y=0 仓库 1 储能 1 碎片 1
// Y=1 仓库 2 储能 2 碎片 2
// Y=2 仓库 3 储能 3 碎片 3
// Y=3 仓库 4 储能 4 碎片 4
// Y=4 末段·常规 末段·碎片
// ：末段由 Y=5 挪回原高度 Y=4（引擎只画父→子直线，横向干线画不出，故不再留空行）。
// 包络 X 1..5（5 宽）x Y 0..4（5 高）—— 落在原版包络 X 0..6 / Y 0..8 之内。
// 两个末段节点同排 Y=4 并排（常规 X=2 / 碎片 X=4），Lv17 二选一（互斥），选定后 Lv18~20 整段跟随。
//
// 每个方块仍是同一坐标连买 4 次（Lv2 覆盖 Lv1，见 FWTResearchBlock）。
// ---------------------------------------------------------------------------
void UWTResearchTreeBase::ConfigureMergedTree(const FText& DisplayName, const FText& Description)
{
    mDisplayName           = DisplayName;
    mPreUnlockDisplayName  = DisplayName;
    mPreUnlockDescription  = Description;
    mPostUnlockDescription = Description;

 // 重建前先清空方块登记表：ConfigureMergedTree 每次进世界都会对 CDO 重跑一遍，
 // 不清就会把上一轮的 block 累加进去 ⇒ 同一坐标登记两份 ⇒ 推进时错位。
    WT_Blocks().Reset();

    const EWTUpgradeTrack Tracks[3] = {
        EWTUpgradeTrack::Storage,
        EWTUpgradeTrack::PowerStorage,
        EWTUpgradeTrack::Accelerator,
    };

    TArray<TObjectPtr<UFGResearchTreeNode>> Nodes;
    Nodes.Reserve(14 * 4);   // 12 阶段方块 + 2 末段方块 = 14 个方块（初挂各 1 个 Lv1 节点）

    UFGResearchTreeNode* Stage4Last[3] = { nullptr, nullptr, nullptr };   // 保留登记（末段父已改由 ChildrenAndRoads 表达，此处仅备查）

    for (int32 ti = 0; ti < 3; ++ti)
    {
        UFGResearchTreeNode* PrevTileLast = nullptr;   // 上一节点层的同级（同一条横排里向左相邻）
        for (int32 Stage = 1; Stage <= 4; ++Stage)
        {
 // 坐标口径（与结构图一致）：列 X = 研究种类（1/3/5 = 仓库/储能/碎片，间距 2 给末段留空隙），行 Y = 节点层（0/1/2/3）。
            UFGResearchTreeNode* TileLast =
                WT_MakeTile(GetTransientPackage(), Tracks[ti], Stage, /*CoordX=*/1 + ti * 2, /*CoordY=*/Stage - 1,
                            PrevTileLast, Nodes);
            PrevTileLast = TileLast;
        }
        Stage4Last[ti] = PrevTileLast;
        (void)Stage4Last[ti];   // 明确仅为登记/调试用，避免赋值未使用告警
    }

 // 末段连线整理末段一团跨列斜线太乱，照设计图摆整齐）。
 //
 // 证据（本轮 [wt-nd] VANILLA dump）
 // · 原版节点绝大多数 `Parents=1` —— **一个父 = 一条线**；
 // · 全树唯一的 `Parents=4` 是汇合枢纽，四条线是**扇形汇到同一个点**（(1,0)(2,0)(4,0)(5,0)→(3,3)），
 // 同源同汇 ⇒ 不交叉。
 // ⇒ 旧版给两个末段各挂三轨全部父 = 每块 3 条线、共 6 条；而三轨列 X=1/3/5 与末段列 X=2/4
 // **交错**，必然出现 (1,3)-(4,4)、(5,3)-(2,4) 这种跨两列的长斜线互相穿插 ⇒ 图上乱成一团。
 //
 // 设计图那种三轨先汇入一条共享干线、再从中间分两根下来MAM 画不出来（没有总线/干线拐点概念，
 // 它只画父坐标→子坐标的直连）。所以改成 **就近双父、零交叉**
 // 常规(2,4) ← 仓库轨(1,3) + 储能轨(3,3)
 // 碎片(4,4) ← 储能轨(3,3) + 碎片轨(5,3)
 // 四条边 (1,3)-(2,4)、(3,3)-(2,4)、(3,3)-(4,4)、(5,3)-(4,4) 两两成V、互不交叉；
 // 三轨全部保持与末段的连线（中间储能轨同时喂两块，最像设计图里那条中间分叉）。
 // 功能完全不受影响：末段任一轨 Lv16 即可解锁由揭示链保证（下面把 NodesToUnhide 写在
 // **三轨** 的 Lv16 上），与图上画几条线无关 —— 单轨模式下三轨只能走一条，必须 ANY-of 揭示。
 // 第二轮修正（截图：干线出来了，但混着斜线）
 // 确认 MAM **同时**画两样东西
 // ① 子节点 `Parents` → 父坐标 的**直连斜线**（末段 Parents=2 就是那两条斜线）；
 // ② 父节点 `ChildrenAndRoads` 的 Points 折线（我们写的三段正交路径）。
 // 两者叠在一起 ⇒ 干线 + 斜线 = 仍然乱。
 // 因此末段的 **Parents 清空**，连线只留父侧 `ChildrenAndRoads` 的正交折线。
 // · 原版根节点 `Parents=0` 但 `ChildrenAndRoads=1`，图上照样有线 ⇒ 画线靠父侧折线，不靠 Parents；
 // · 显示（何时出现）由 `UnhiddenBy` 控制（末段写了三轨 3 条），与 Parents 无关
 // （原版父=0 的根是 UnhiddenBy=0 才常显；我们 UnhiddenBy≠0 ⇒ 仍按揭示链显隐）。
    TArray<FWTLinkTarget> PlainParents, BoostParents;   // 故意留空：不让 MAM 画父→子的斜直线

    UFGResearchTreeNode* PlainFirst = nullptr;
    UFGResearchTreeNode* BoostFirst = nullptr;
 // 末段两块（常规 X=2 / 碎片 X=4，同排并排、落在三轨列间空隙），Lv17 二选一。
 // 由 Y=5 挪回原高度 Y=4（引擎只画父→子直线，横向干线画不出，不再为干线留空行）。
    WT_MakeFinalTile(GetTransientPackage(), EWTFinalRoute::Plain, /*CoordY=*/4, PlainParents, Nodes, &PlainFirst, /*CoordX=*/2);
    WT_MakeFinalTile(GetTransientPackage(), EWTFinalRoute::Boost, /*CoordY=*/4, BoostParents, Nodes, &BoostFirst, /*CoordX=*/4);

 // **恢复揭示链**只买 T1/T2 却看到 LV5~LV20 全部方块）。
 //
 // 为什么必须写 `UnhiddenBy` / `NodesToUnhide`（原版数据实证，见 [wt-nd] VANILLA dump）
 // · 根节点：`Parents=0 / UnhiddenBy=0 / NodesToUnhide=7` ⇒ **一开始就显示**，买完后揭示 7 个；
 // · 中间层：`Parents=1 / UnhiddenBy=4 / NodesToUnhide=0` ⇒ **初始不在显示集**，要靠别人的
 // `NodesToUnhide` 点到自己的坐标才出现。
 // ⇒ 节点是否出现在图上**由揭示链决定，与 `Parents` 无关**（Parents 只画线/表达从属）。
 // 我们此前只写 `Parents`、两条都不写 ⇒ 所有节点都带上根节点语义（UnhiddenBy=0）
 // ⇒ 14 个方块全量常显。这正是看到 LV5 起也露出的原因。
 //
 // 与 11-05不建揭示链的关系（那次节点 2 有两个前置条件）
 // MAM 面板里的前置条件列表读的是 schematic 的 `mSchematicDependencies`（见
 // Remote_FactoryUpgradeResearch.cpp 的 AddPurchasedDep/AddNotPurchasedDep），
 // **不是** UnhiddenBy/NodesToUnhide（后者只控制显隐）。故恢复揭示链不会多出前置条目。
 //
 // 写法约束（避免 11-05 踩过的自环）
 // · 块内 4 级同坐标 ⇒ **块内绝不写揭示**（写同坐标即自环，被揭示者永不显形）；
 // · 揭示链只跨块（同轨上一阶段方块 → 本阶段方块），坐标必然不同。
 // · 每个非首块节点**恰好一条** `UnhiddenBy`（指回上一阶段方块坐标），
 // 父节点 `NodesToUnhide` 追加本块坐标 ⇒ 与原版中间层 UnhiddenBy=1 组同形。
    for (int32 ti = 0; ti < 3; ++ti)
    {
        for (int32 Stage = 2; Stage <= 4; ++Stage)
        {
            const int32 PX = 1 + ti * 2;
            const int32 FromY = Stage - 2;   // 上一阶段方块所在行
            const int32 ToY   = Stage - 1;   // 本阶段方块所在行
            UFGResearchTreeNode* From = WT_FindLevelNode(ti, Stage - 1, /*Lv=*/4);
            UFGResearchTreeNode* To   = WT_FindLevelNode(ti, Stage,     /*Lv=*/1);
            if (From && To)
            {
                WT_LinkUnhide(From, To);     // 揭示链只挂 LV1（To.UnhiddenBy += From）
 // ChildrenAndRoads 必须写在父块当前可见的每个等级上（LV1~4 共用同一坐标、
 // 升级会换成下一级节点对象）。旧版只写在 LV4（不在 mNodes、不可见）
 // ⇒ 可见父节点永远没有 ChildrenAndRoads ⇒ MAM 画不出父→子连线。
 // 4 级都写，无论推进到哪一级，可见父节点都带 ChildrenAndRoads ⇒ 连线持续。
                for (int32 PLv = 1; PLv <= 4; ++PLv)
                {
                    if (UFGResearchTreeNode* FromLv = WT_FindLevelNode(ti, Stage - 1, PLv))
                    {
                        WT_AddChildRoad(FromLv, WT_MakeLink(To));
                    }
                }
 // 基础连线来自子节点 Parents：给本阶段 4 个等级都挂父节点，
 // 否则升到 LV2~LV4 后当前节点换成无 Parents 的新对象，连线会闪没。
                for (int32 Lv = 1; Lv <= 4; ++Lv)
                {
                    if (UFGResearchTreeNode* ToLv = WT_FindLevelNode(ti, Stage, Lv))
                    {
                        WT_AppendLinkElem(ToLv, TEXT("Parents"), WT_MakeLink(From));
                    }
                }
            }
            else
            {
                WT_WARNF(TEXT("[wt-unhide] track %d stage %d: link nodes missing (from=%s to=%s)."),
                         ti, Stage, From ? TEXT("y") : TEXT("n"), To ? TEXT("y") : TEXT("n"));
            }
        }
    }
 // 末段揭示链 + 父侧连线补齐（ 重写，配合上面就近双父）。
 //
 // · 揭示（NodesToUnhide / UnhiddenBy）：仍写**三轨全部** —— 这些字段只控制节点何时出现在图上，
 // 不决定画几条线；写三轨才能保证单轨模式下任一轨走到 Lv16都能揭示末段（ANY-of，与 schematic 门禁一致）。
 // · 图上的连线（Parents / ChildrenAndRoads）：**只补那两个就近父**，与 WT_MakeFinalTile 构造时写入的
 // Parents 保持一致。旧版在这里对三轨全部追加 Parents 且正向/反向各写一遍，正是跨列斜线乱成一团的来源。
 // · WT_FindLevelNode 的 Level 是**块内 1..4**（非全局等级）：阶段 4 的末级传 4（=全局 Lv16）。
    for (UFGResearchTreeNode* FinalFirst : { PlainFirst, BoostFirst })
    {
        if (!FinalFirst)
        {
            continue;
        }
 // 揭示：三轨 Lv16 → 本末段（任一轨到达即可见）
        for (int32 ti = 0; ti < 3; ++ti)
        {
            if (UFGResearchTreeNode* S4Last = WT_FindLevelNode(ti, 4, /*Lv=*/4))
            {
                WT_AppendLinkElem(S4Last, TEXT("NodesToUnhide"), WT_MakeLink(FinalFirst));
                WT_AppendLinkElem(FinalFirst, TEXT("UnhiddenBy"), WT_MakeLink(S4Last));
            }
        }
 // 画线：只给就近双父补 ChildrenAndRoads（父→子那份；子侧 Parents 已在 WT_MakeFinalTile 写好）。
 // 常规(2,4) ← 仓库(1,3)+储能(3,3)；碎片(4,4) ← 储能(3,3)+碎片(5,3)。（末段已挪回 Y=4）
        const bool bIsPlain = (FinalFirst == PlainFirst);
        const int32 ParentTracks[2] = { bIsPlain ? 0 : 1, bIsPlain ? 1 : 2 };
        for (int32 pi = 0; pi < 2; ++pi)
        {
            for (int32 PLv = 1; PLv <= 4; ++PLv)   // 父块 4 级都写：无论推进到哪一级，可见父节点都带线
            {
                if (UFGResearchTreeNode* S4Lv = WT_FindLevelNode(ParentTracks[pi], 4, PLv))
                {
                    WT_AddChildRoad(S4Lv, WT_MakeLink(FinalFirst));
                }
            }
        }
    }

 // 可见性由揭示链驱动：mNodes 含全部方块当前级，未解锁的由 UnhiddenBy/NodesToUnhide
 // 控制显隐（不在此过滤）。不再用 WT_IsBlockUnlocked 预先裁剪。
    mNodes = WT_BuildLiveNodes(nullptr);   // CDO 建树期无 World ⇒ 两条末段路线都保留；进世界后由带 World 的重建覆盖

 // 定向探针（不改设计，只加）：三轨竖线已出，但
 // 第4阶段(LV16) → 末段(LV17)的汇聚连线没有。这里回读三条轨阶段4末级
 // 与两个末段块 Lv17 的 Parents / ChildrenAndRoads，判断是没写进去还是
 // 写了但 MAM 不画。
    for (UFGResearchTreeNode* F : { PlainFirst, BoostFirst })
    {
        if (F)
        {
            WT_DumpNodeLinks(F, TEXT("FINAL-Lv17"));
        }
    }
    for (int32 ti = 0; ti < 3; ++ti)
    {
        if (UFGResearchTreeNode* S4 = WT_FindLevelNode(ti, 4, /*Lv=*/4))
        {
            WT_DumpNodeLinks(S4, FString::Printf(TEXT("STAGE4-Lv16-track%d"), ti));
        }
    }

 // **：必须非空**（这一版把上一轮的清空验证结论固化了）。
 //
 // 上一轮按排查清单做了清空验证，结果反向证明清空是**错**的
 // · 清空后每次开 MAM 仍然固定抛 —— `index 0 from 'GetUnlockDependencies_ReturnValue'
 // of length 0 in BPW_MAMTree_ListButtonInfo:SetContent`；
 // · 而且**点节点时**出现 `FGSchematic::GetType: class was nullpeter` +
 // `FGSchematic::GetTimeToComplete: class was nullpeter`
 // ⇒ UI 侧拿到的 schematic 是 **NULL**；
 // · 可我们的 C++ 探针在**同一批节点**上拿到的是正常值（`GetNodeSchematic=WTUpg_Cap_S1_L01`）
 // ⇒ 数据是好的，是 **UI 那条路提前中断了**。
 // 机理：`SetContent` 第一行就 `GetUnlockDependencies()[0]`，数组空 ⇒ 蓝图抛异常中断
 // ⇒ 后面绑定 schematic / 图标 / 可研究状态的代码**一条都没跑** ⇒ 方块只剩空壳、点不动。
 //
 // 所以：依赖必须**非空**，但**不能承载真实门槛**。
 //
 // 二次修正（上一版挂 T1 里程碑 ⇒ 整棵树全灰、点不了）
 // 上一版把T1 里程碑已购挂成树解锁依赖。结果在**没买 T1 的存档**里
 // `[wt-diag] unlocked=0` ⇒ MAM 把整棵树判为 Locked ⇒ 图区全灰。
 // 而节点自身的入口门禁本来就是T1 已购（`mSchematicDependencies` 第 ① 层），
 // 该拦的地方一点没漏 —— 让整棵树背这个门槛纯属重复且致命。
 // ⇒ 改用 `UWT_AlwaysMetDep`：非空（绕过 SetContent 的 [0] 越界）且恒为真（树恒解锁）。
 //
 // ⚠ 还有一个必须配套的点：本树是运行时注册的，注册时机晚于
 // `AFGResearchManager::PopulateResearchTreeList` ⇒ 管理器可能压根没跑过解锁判定。
 // 配套修复在 `Remote_FactoryGameWorldModule.cpp` 的 `[wt-diag]` 段
 // 在权威侧调用 `UpdateUnlockedResearchTrees()`（幂等），并打刷新前后的 unlocked 值。
 //
 // 崩溃修复（根因）：研究树 CDO 会被引擎在处理树时重新初始化，
 // 连带清空 mUnlockDependencies（表现为 MAM 列表按钮 SetContent 报 "GetDependecyData of length 0"）
 // 并销毁以 CDO 为 Outer 的子节点（节点悬空 → 开 MAM 调 GetNodeSchematic 读野指针崩溃）。
 // 节点已改为 GetTransientPackage() 为 Outer 并 AddToRoot()，不再随 CDO 重建被销毁；
 // 依赖则用下面的自愈方法补回，且 WT_AdvanceResearchBlocks 每次推进后也会重新武装。
    EnsureUnlockDependencies();

 // 判定位：T1 里程碑到底买了没有 + 树在 MAM 眼里是 Locked(0) 还是 Unlocked(1)。
 // 期望（买了 T1）：purchased=1，status=1。若 purchased=0 ⇒ 一切全灰都只是还没买卡。
    {
        bool bT1 = false;
        int32 TreeStatus = -1;
 // 注意：这里是**树 CDO**（ConfigureMergedTree 由 WT_BuildResearchTrees 对 CDO 调用），
 // CDO 的 GetWorld() 恒为 null ⇒ 必须从 GEngine 的世界上下文里取当前世界。
        UWorld* W = nullptr;
        if (GEngine)
        {
            for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
            {
                if (Ctx.World())
                {
                    W = Ctx.World();
                    break;
                }
            }
        }
        if (W)
        {
            if (const AFGSchematicManager* SM = AFGSchematicManager::Get(W))
            {
                bT1 = SM->IsSchematicPurchased(URemote_FactoryMilestone::StaticClass());
            }
            TreeStatus = (int32)UFGResearchTree::GetResearchTreeStatus(GetClass(), W);
        }
        WT_WARNF(TEXT("[wt-probe] T1 milestone purchased=%d | tree status=%d (0=Locked 1=Unlocked) | unlockDeps=%d | world=%s"),
                 bT1 ? 1 : 0, TreeStatus, mUnlockDependencies.Num(),
                 W ? TEXT("ok") : TEXT("NULL"));
    }

    WT_WARNF(TEXT("[wt-node] merged tree '%s': %d nodes (= 14 tiles x 4 levels), unlockDeps=%d."),
             *DisplayName.ToString(), Nodes.Num(), mUnlockDependencies.Num());

 // ============================================================================================
 // 探针：MAM 节点空方块到底断在哪一环（两轮仍空白）
 //
 // 节点 icon 的链路假设
 // 节点 widget → UFGResearchTreeNode::GetNodeSchematic()（蓝图实现，读 mNodeDataStruct.Schematic）
 // → UFGSchematic CDO 的 mSchematicIcon(FSlateBrush) → 画出来
 //
 // 三个可能断点，本探针一次全查
 // ① mNodeDataStruct 里**以 Schematic 开头的字段有几个**（我们按前缀写、蓝图按精确名读 ⇒ 可能不是同一个）
 // ② C++ 直接调 GetNodeSchematic() 是否非空 —— 这就是 MAM widget 取 schematic 的同一条路
 // （BlueprintImplementableEvent 在 C++ 里调用会走蓝图 Event Graph，拿到的是真值，不是我们的 dump）
 // ③ 拿到 schematic 后，CDO 的 mSchematicIcon 里 ResourceObject 是否非空
 // ============================================================================================
    {
        UFGResearchTreeNode* N0 = Nodes.Num() > 0 ? Nodes[0].Get() : nullptr;
        if (N0)
        {
            FString MemberDump;
            int32 SchematicLike = 0;
            if (FStructProperty* NP = FindFProperty<FStructProperty>(N0->GetClass(), TEXT("mNodeDataStruct")))
            {
                if (NP->Struct)
                {
                    for (TFieldIterator<FProperty> It(NP->Struct); It; ++It)
                    {
                        MemberDump += FString::Printf(TEXT("%s(%s) "), *It->GetName(), *It->GetClass()->GetName());
                        if (It->GetName().StartsWith(TEXT("Schematic")))
                        {
                            ++SchematicLike;
                        }
                    }
                }
            }
            WT_WARNF(TEXT("[wt-probe] mNodeDataStruct fields (Schematic* count=%d): %s"),
                     SchematicLike, *MemberDump);
        }

 // 坐标唯一性自证：MAM 按坐标摆节点，重叠即互相遮盖（曾经 56 节点只显示 14 个方块）。
 // 期望：unique == nodes.Num()。若 unique 远小于节点数 ⇒ 布局又退回"多级共坐标"。
        {
            TSet<FIntPoint> Uniq;
            for (const TObjectPtr<UFGResearchTreeNode>& NP : Nodes)
            {
                UFGResearchTreeNode* N = NP.Get();
                if (!N)
                {
                    continue;
                }
                void*   Data  = nullptr;
                UStruct* Scope = nullptr;
                WT_GetNodeDataScope(N, Data, Scope);
                if (!Data || !Scope)
                {
                    continue;
                }
                if (FStructProperty* CoordProp =
                        CastField<FStructProperty>(WT_FindStructMember(Scope, TEXT("Coordinates"))))
                {
                    void* CoordData = CoordProp->ContainerPtrToValuePtr<void>(Data);
                    int32 X = -1, Y = -1;
                    if (FIntProperty* XP = CastField<FIntProperty>(
                            WT_FindStructMember(CoordProp->Struct, TEXT("X"))))
                    {
                        X = *XP->ContainerPtrToValuePtr<int32>(CoordData);
                    }
                    if (FIntProperty* YP = CastField<FIntProperty>(
                            WT_FindStructMember(CoordProp->Struct, TEXT("Y"))))
                    {
                        Y = *YP->ContainerPtrToValuePtr<int32>(CoordData);
                    }
                    Uniq.Add(FIntPoint(X, Y));
                }
            }
            WT_WARNF(TEXT("[wt-probe] coordinates: %d unique / %d nodes %s"),
                     Uniq.Num(), Nodes.Num(),
                     (Uniq.Num() == Nodes.Num()) ? TEXT("(OK, no overlap)")
                                                 : TEXT("(OVERLAP! nodes will hide each other)"));
        }

        for (int32 i = 0; i < 3 && i < Nodes.Num(); ++i)
        {
            UFGResearchTreeNode* N = Nodes[i].Get();
            if (!N)
            {
                continue;
            }
 // 这一行是判定位：若 NULL，说明蓝图读的结构体字段与我们写的不是同一个
 // ⇒ 节点 widget 拿不到 schematic ⇒ 方块里什么都不画（与空方块现象吻合）。
            const TSubclassOf<UFGSchematic> S = N->GetNodeSchematic();
            FString BrushRes = TEXT("<no schematic>");
            FString SizeTxt = TEXT("?");
            if (S)
            {
                if (UFGSchematic* CDO = S->GetDefaultObject<UFGSchematic>())
                {
                    if (FStructProperty* BP =
                            FindFProperty<FStructProperty>(CDO->GetClass(), TEXT("mSchematicIcon")))
                    {
                        if (BP->Struct)
                        {
                            void* Mem = BP->ContainerPtrToValuePtr<void>(CDO);
                            if (FObjectProperty* RO = CastField<FObjectProperty>(
                                    BP->Struct->FindPropertyByName(TEXT("ResourceObject"))))
                            {
                                UObject* Obj = RO->GetObjectPropertyValue(RO->ContainerPtrToValuePtr<void>(Mem));
                                BrushRes = Obj ? Obj->GetName() : TEXT("<brush resource NULL>");
                            }
 // #45 验证：回读 mSchematicIcon.ImageSize（FVector2D），
 // 确认我们对齐原版基准的尺寸真的写进去了。
                            if (FProperty* ISP2 = BP->Struct->FindPropertyByName(TEXT("ImageSize")))
                            {
                                if (FStructProperty* VecProp = CastField<FStructProperty>(ISP2))
                                {
                                    void* VecMem = VecProp->ContainerPtrToValuePtr<void>(Mem);
                                    float vx = 0.f, vy = 0.f;
                                    if (FProperty* Xp = VecProp->Struct->FindPropertyByName(TEXT("X")))
                                    {
                                        if (FNumericProperty* Xn = CastField<FNumericProperty>(Xp))
                                        {
                                            vx = Xn->GetFloatingPointPropertyValue(Xn->ContainerPtrToValuePtr<void>(VecMem));
                                        }
                                    }
                                    if (FProperty* Yp = VecProp->Struct->FindPropertyByName(TEXT("Y")))
                                    {
                                        if (FNumericProperty* Yn = CastField<FNumericProperty>(Yp))
                                        {
                                            vy = Yn->GetFloatingPointPropertyValue(Yn->ContainerPtrToValuePtr<void>(VecMem));
                                        }
                                    }
                                    SizeTxt = FString::Printf(TEXT("(%.0f,%.0f)"), vx, vy);
                                }
                            }
                        }
                    }
                }
            }
 // 成本栏诊断：MAM成本区显示英文占位（No Unlock Cost Assure）时，
 // 先确认是成本数组为空还是schematic 为 null还是玩家已有材料 ⇒ 剩余成本空。
 // GetCost / GetUnlocks 均为 public static，和 MAM 面板读的是同一份数据（CDO）。
            int32 CostNum = -1, UnlockNum = -1;
            FString CostTxt = TEXT("-");
            if (S)
            {
                const TArray<FItemAmount> Cost = UFGSchematic::GetCost(S);
                CostNum = Cost.Num();
                UnlockNum = UFGSchematic::GetUnlocks(S).Num();
                for (int32 c = 0; c < CostNum && c < 3; ++c)
                {
                    UClass* IC = Cost[c].ItemClass.Get();
                    CostTxt += FString::Printf(TEXT("%s x%d; "),
                                               IC ? *IC->GetName() : TEXT("NULL"), Cost[c].Amount);
                }
            }
            WT_WARNF(TEXT("[wt-probe] node[%d] GetNodeSchematic=%s | cost=%d lines [%s] unlocks=%d | icon=%s iconSize=%s"),
                     i, S ? *S->GetName() : TEXT("NULL"), CostNum, *CostTxt, UnlockNum, *BrushRes, *SizeTxt);
        }

 // ============================================================================================
 // 决定性探针：**让游戏自己回答这个节点能不能研究**。
 //
 // 一手入口（`FGResearchManager.h:252`）
 // `UFUNCTION(BlueprintCallable) bool CanResearchBeInitiated(TSubclassOf<UFGSchematic>)`
 // —— MAM 里节点按钮能不能点，最终收敛到它。逐个节点打三件事
 // ① canResearch —— 游戏认不认这个节点可研究
 // ② deps 条数 / 每条 `AreDependenciesMet(World)` 的真值
 // ③ 哪条依赖返回 0，就是全灰点不动的真凶（其余环节已逐项排除
 // 坐标 56/56 唯一、树 status=1 已解锁、56 个 schematic 全部可解、图标资源非空）
 //
 // 判读
 // · canResearch 全 1 ⇒ 后端没问题，剩下的是**渲染/UI**侧
 // · canResearch 全 0 且某条依赖恒 0 ⇒ 锁定那条依赖（多半是我们自己的 Dep 子类）
 // ============================================================================================
        {
            UWorld* PW = nullptr;
            if (GEngine)
            {
                for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
                {
                    if (Ctx.World())
                    {
                        PW = Ctx.World();
                        break;
                    }
                }
            }
            AFGResearchManager* RM = PW ? AFGResearchManager::Get(PW) : nullptr;
            if (!RM)
            {
                WT_WARNF(TEXT("[wt-res] research manager not available at tree-build time -- probe skipped."));
            }
            else
            {
                int32 UnmetChecks = 0;
                int32 CanCount    = 0;
                for (int32 i = 0; i < Nodes.Num(); ++i)
                {
                    UFGResearchTreeNode* N = Nodes[i].Get();
                    const TSubclassOf<UFGSchematic> S = N ? N->GetNodeSchematic() : nullptr;
                    if (!S)
                    {
                        continue;
                    }

                    TArray<UFGAvailabilityDependency*> Deps;
                    UFGSchematic::GetSchematicDependencies(S, Deps);

                    FString DepText;
                    bool bAllMet = true;
                    for (UFGAvailabilityDependency* D : Deps)
                    {
                        const bool bMet = D && D->AreDependenciesMet(PW);
                        if (!bMet)
                        {
                            bAllMet = false;
                            ++UnmetChecks;
                        }
                        DepText += FString::Printf(TEXT("%s=%d "),
                                                   D ? *D->GetClass()->GetName() : TEXT("NULL"), bMet ? 1 : 0);
                    }

                    const bool bCan = RM->CanResearchBeInitiated(S);
                    if (bCan)
                    {
                        ++CanCount;
                    }
 // 只打前 14 条 + 所有不可研究的，避免 56 行刷屏。
                    if (i < 14 || !bCan)
                    {
                        WT_WARNF(TEXT("[wt-res] node[%2d] %-22s canResearch=%d deps=%d allMet=%d %s"),
                                 i, *S->GetName(), bCan ? 1 : 0, Deps.Num(), bAllMet ? 1 : 0, *DepText);
                    }
                }
                WT_WARNF(TEXT("[wt-res] summary: %d/%d nodes canResearch, %d unmet dependency checks."),
                         CanCount, Nodes.Num(), UnmetChecks);
            }
        }
    }

 // 连线自证：把两条代表节点的 Parents 回读进 + 原版 ChildrenAndRoads 布局留档。
 // 判读法：node[1] = 第 1 格 L2（父 = 同坐标 L1，即 (1,0)）；node[4] = 第 2 格 L1（父 = L4，(1,0)）。
 // 元素里的数值字段应等于父节点坐标；若元素里有对象引用，应等于父节点对象名。
    WT_DumpVanillaRoadSchemaOnce();
    static const int32 kProbes[2] = { 1, 4 };
    for (int32 i = 0; i < 2; ++i)
    {
        UFGResearchTreeNode* N = Nodes.IsValidIndex(kProbes[i]) ? Nodes[kProbes[i]].Get() : nullptr;
        if (!N)
        {
            continue;
        }
        void* D = nullptr;
        FArrayProperty* Arr = WT_FindLinkArray(N, TEXT("Parents"), D);
        if (!Arr)
        {
            WT_WARNF(TEXT("[wt-link] selfcheck node[%d]: Parents array missing."), kProbes[i]);
            continue;
        }
        UScriptStruct* S = CastField<FStructProperty>(Arr->Inner)->Struct;
        FScriptArrayHelper H(Arr, Arr->ContainerPtrToValuePtr<void>(D));
        int32 nx = -1;
        int32 ny = -1;
        WT_ReadNodeCoord(N, nx, ny);
        FString Body;
        if (H.Num() > 0)
        {
            Body = WT_StructValueText(S, H.GetRawPtr(0), 1);
        }
        WT_WARNF(TEXT("[wt-link] selfcheck node[%d] '%s' coord=(%d,%d) Parents=%d elem=%s"),
                 kProbes[i], *N->GetName(), nx, ny, H.Num(), *Body);
    }
}

// ---------------------------------------------------------------------------
// 崩溃修复：解锁依赖自愈。
// 研究树 CDO 被引擎重初始化时会清空 mUnlockDependencies（UI 列表按钮读 [0] 越界 ⇒ 报错），
// 故每次都自查：若为空则重建一个恒真依赖（UWT_AlwaysMetDep）。该依赖非空 ⇒ 绕过 [0] 越界，
// 恒为真 ⇒ 树恒解锁。依赖对象以 GetTransientPackage() 为 Outer + AddToRoot，不随 CDO 重建被销毁。
// 在 ConfigureMergedTree 末尾与 WT_AdvanceResearchBlocks 每次推进后都会调用，确保时刻非空。
// ---------------------------------------------------------------------------
void UWTResearchTreeBase::EnsureUnlockDependencies()
{
 // 已非空则不动（幂等），避免每 1s 定时器反复 NewObject 污染 transient package。
    if (mUnlockDependencies.Num() > 0)
    {
        return;
    }
    UWT_AlwaysMetDep* Dep = NewObject<UWT_AlwaysMetDep>(GetTransientPackage());
    if (Dep)
    {
        Dep->AddToRoot();   // 工程纪律：运行时 NewObject 必须钉住
        mUnlockDependencies.Add(Dep);
        WT_WARNF(TEXT("[wt-node] EnsureUnlockDependencies: re-armed tree unlock dep (num=%d)."),
                 mUnlockDependencies.Num());
    }
    else
    {
        WT_WARNF(TEXT("[wt-node] EnsureUnlockDependencies: NewObject<UWT_AlwaysMetDep> returned null; "
                      "MAM tree list button may keep the vanilla index-0 warning."));
    }
}

// ---------------------------------------------------------------------------
// 单轨版本（ 起不再注册，保留给三个旧树类用）。
// ---------------------------------------------------------------------------
void UWTResearchTreeBase::ConfigureTree(EWTUpgradeTrack Track, const FText& DisplayName)
{
    mDisplayName          = DisplayName;
    mPreUnlockDisplayName = DisplayName;
    mPreUnlockDescription = FText::FromString(
        TEXT("通过 MAM 逐级解锁智能工厂的升级建筑。每级成本递增，对应建筑按等级自动强化。"));
    mPostUnlockDescription = mPreUnlockDescription;

    TArray<TObjectPtr<UFGResearchTreeNode>> Nodes;
    Nodes.Reserve(4 * 4);

    UFGResearchTreeNode* PrevTileLast = nullptr;
    for (int32 Stage = 1; Stage <= 4; ++Stage)
    {
        PrevTileLast = WT_MakeTile(GetTransientPackage(), Track, Stage, /*CoordX=*/0, /*CoordY=*/Stage - 1,
                                   PrevTileLast, Nodes);
    }
    mNodes = Nodes;

    WT_WARNF(TEXT("[wt-node] %s: attached %d nodes (4 tiles x 4 levels)."),
             *DisplayName.ToString(), Nodes.Num());
}

TArray<TSubclassOf<UFGResearchTree>> WT_GetAllResearchTrees()
{
 // 恢复上架走第二条路→MAM 写入）。
 // ~ 期间这里硬返回空数组（MAM 里没有智能工厂树）。
 // 现在挂到 WT_FEATURE_MAM_RESEARCH 总闸上：闸开=注册这一棵三合一树（15 方块 / 60 节点），
 // 闸关=仍旧返回空。两处必须同开同关 —— 只翻闸门不返回树 = MAM 里依旧什么都没有；
 // 只返回树不开闸门 = 树在、节点点不了（schematic 没进 mSchematics）。
    TArray<TSubclassOf<UFGResearchTree>> Out;
    if (WT_FEATURE_MAM_RESEARCH)
    {
 // ：返回资产类（而非 C++ 类）—— MAM 只给资产树画连线。
        Out.Add(WT_GetTreeClass());
    }
    return Out;
}

void WT_BuildResearchTrees()
{
 // 崩溃根治（注册期 AV @0x1e30b0328）
 // 旧实现用函数内 `static bool bBuilt` 让整棵树在**整个进程内只建一次**。结果第二次进图
 // （再加载存档/返回后重进）时这里直接 return，树 CDO 的 mNodes 仍指向上一张地图残留的节点；
 // 世界重载后这些指针已失效（内存被复用），而 SML 在 INITIALIZATION 的
 // AutoRegisterResearchTreeReferences() 会**无任何保护地**遍历 mNodes 调 GetNodeSchematic()
 // → FindFunctionChecked → GetClass() → EXCEPTION_ACCESS_VIOLATION（ 0x1e30b0328）。
 // 同时 WT_Blocks() 也会残留在上一会话的悬空节点上，与 mNodes 失步。
 // 故：每次进图（CONSTRUCTION）都必须重建，绝不做进程级缓存。
    UWTResearchTreeBase* CDO = Cast<UWTResearchTreeBase>(WT_GetTreeClass()->GetDefaultObject());
    if (!CDO)
    {
        WT_WARNF(TEXT("[research-tree] merged tree CDO missing"));
        return;
    }

 // 第二次换档崩溃根治（必须在本世界取节点之前）
 // `GWT_LinkTplSrc` 指向上一个世界里的原版 MAM 节点实例，世界一换即悬空；
 // 而 `IsValidLowLevelFast()+IsA` 对槽位被同类型对象复用会误判通过（见函数上方长注释），
 // 导致用指向别人的旧指针读 Parents → Assert IsValidLowLevel（前置 Other object in slot）。
 // 这里在每个世界 CONSTRUCTION 建树前无条件让模板缓存失效，强制本世界重取。
    WT_ResetLinkTemplateCache();

 // root 节点泄漏修复：上一世界 `WT_MakeTile/WT_MakeFinalTile` 对每个节点
 // `AddToRoot()` 但从不 `RemoveFromRoot`，每进一次世界泄漏 14×4=56 个常驻 UObject（对象表只增不减）。
 // 进新世界 CONSTRUCTION 时，上一世界的节点因 AddToRoot 仍存活（防 GC），此处先 RemoveFromRoot 释放，
 // 再 Reset 让本世界重建；ConfigureMergedTree 同帧内重塞 mNodes，二者之间无 GC 间隙 ⇒ 不会悬空。
 // （注意：旧树 CDO 的 mNodes 仍指向这些旧节点，但 ConfigureMergedTree 随后 `mNodes=Nodes` 整体覆盖，
 // 丢弃旧引用；Release 与覆盖在同一同步调用内完成，无中途 GC 风险。）
    for (FWTResearchBlock& B : WT_Blocks())
    {
        for (UFGResearchTreeNode* N : B.Levels)
        {
            if (N)
            {
                N->RemoveFromRoot();
            }
        }
    }
    WT_Blocks().Reset();

    CDO->ConfigureMergedTree(
        WT_LOCTEXT("Tree_Remote_Factory", "智能工厂"),
        WT_LOCTEXT("TreeDesc_Remote_Factory",
            "Research the Smart Factory's upgrade buildings level by level in the MAM. "
            "Each level costs more than the last; the matching building scales automatically."));

    WT_LOGF(TEXT("[research-tree] built the merged MAM tree (15 tiles x 4 levels = 60 schematics)."));

 // 连线诊断：把原版 vs 我们的连线字段逐字段打印，前缀 [wt-cmp]，供对照定位。
    WT_DumpConnectionComparisonOnce();
}
