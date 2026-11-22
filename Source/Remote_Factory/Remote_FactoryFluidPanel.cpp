#include "Remote_FactoryFluidPanel.h"

#include "Remote_FactoryLoc.h"
#include "Remote_FactoryLog.h"
#include "Remote_FactoryUpgrades.h"          // AWTUpgradeCloudFluidUploader / AWTUpgradeCloudFluidDownloader 完整类型
#include "Remote_FactoryUpgradeResearch.h"    // ★2026-11-22 #7 WT_GetTrackLevel / WT_TrackScale / EWTUpgradeTrack（液体云端总容量跟随 MAM 等级）
#include "Blueprint/WidgetTree.h"
#include "Components/Border.h"
#include "Components/BorderSlot.h"            // 1.0.8AV UBorderSlot（内容槽内边距，与固体面板对齐）
#include "Components/Button.h"
#include "Components/ButtonSlot.h"            // ★2026-11-22 #215 行内容槽（HAlign_Fill 撑满整行）
#include "Components/CanvasPanel.h"
#include "Components/CanvasPanelSlot.h"
#include "Components/HorizontalBox.h"
#include "Components/HorizontalBoxSlot.h"
#include "Components/Image.h"                  // ★2026-11-22 #215 液体行小图标
#include "Components/ScrollBox.h"
#include "Components/TextBlock.h"
#include "Components/VerticalBox.h"
#include "Components/VerticalBoxSlot.h"
#include "Engine/Texture2D.h"                  // ★2026-11-22 #215 UFGItemDescriptor::GetSmallIcon 返回类型
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"   // 1.0.8AV FInputModeGameAndUI/GameOnly + SetInputMode/SetIgnore*Input
#include "FGPlayerController.h"                // 1.0.8AV AFGPlayerController::GetGameUI()（摘交互栈防 E 锁死）
#include "UI/FGGameUI.h"                        // 1.0.8AV UFGGameUI 完整类型（RemoveInteractWidget / HasActiveInteractWidget）
#include "Kismet/GameplayStatics.h"        // ★2026-11-22 #7 GetAllActorsOfClass 枚举上传站（TActorIterator 在该 ABI 下枚举不到）
#include "FGCentralStorageSubsystem.h"       // 原版中央存储（下载站取货先查它，面板一并列出）
#include "Resources/FGItemDescriptor.h"      // UFGItemDescriptor::GetForm / GetItemName / EResourceForm
#include "Resources/FGBuildingDescriptor.h"  // 1.1.x 全量液体清单：排除建筑描述符支系（与固体面板同口径）
#include "Styling/CoreStyle.h"
#include "Framework/Text/TextLayout.h"      // ★7 列布局 ETextJustify（FP_MakeCol 对齐）
#include "Widgets/Layout/Anchors.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SWidget.h"
#include "Input/Reply.h"

// 与 Remote_FactoryPanelWidget 同一套 DSP 风（独立文件，各自 static 即可）。
static const FLinearColor P_BG      = FLinearColor(0.043f, 0.055f, 0.078f, 0.97f);
static const FLinearColor P_ACCENT  = FLinearColor(0.290f, 0.780f, 0.900f, 1.f);
static const FLinearColor P_LABEL   = FLinearColor(0.560f, 0.660f, 0.730f, 1.f);
static const FLinearColor P_VALUE   = FLinearColor(0.870f, 0.940f, 0.970f, 1.f);
static const FLinearColor P_GREEN   = FLinearColor(0.380f, 0.900f, 0.640f, 1.f);
static const FLinearColor P_BTN     = FLinearColor(0.095f, 0.125f, 0.165f, 1.f);
static const FLinearColor P_BTN_SEL = FLinearColor(0.290f, 0.780f, 0.900f, 0.90f);
static const FLinearColor P_ON_SEL  = FLinearColor(0.035f, 0.060f, 0.080f, 1.f);
// ★2026-11-22 #215 行悬停高亮：与固体面板 ISEL_FLT_HOVER 同色系（青灰），鼠标悬停整行变亮。
static const FLinearColor P_ROW_HOVER = FLinearColor(0.160f, 0.255f, 0.320f, 1.f);
// ★2026-11-22 按钮高亮：照搬固体站三色分工（选择=亮青 / 取消=暗红 / 清空=深绿）。
static const FLinearColor P_BTN_CANCEL = FLinearColor(0.560f, 0.190f, 0.180f, 0.96f);  // 选中行的【取消】
static const FLinearColor P_ON_CANCEL  = FLinearColor(1.000f, 0.900f, 0.880f, 1.f);    // 取消按钮白字
static const FLinearColor P_BTN_CLEAR  = FLinearColor(0.106f, 0.353f, 0.243f, 0.96f);  // 【清空】深绿

// ★2026-11-22 7 列布局列宽（照搬固体站固定宽 + MinDesiredWidth 对齐口径）。
static const float FP_ROW_GAP   = 10.f;   // 行与行之间的垂直间距（用户要求"单独隔离开"）
static const float FP_COL_NAME   = 150.f;   // 液体名字
static const float FP_COL_AMOUNT = 100.f;   // 当前容量
static const float FP_COL_CAP    = 100.f;   // 总容量（单种上限）
static const float FP_COL_RATE   = 110.f;   // 上传/下载速度
static const float FP_COL_STATE  = 100.f;   // 未下载/正在下载
static const float FP_COL_ACTION_BTN = 72.f;   // 【选择/取消】【清空】按钮最小宽（放大，原26px太小）

// ★2026-11-22 每 tick 刷新的行控件缓存：
// 放在 .cpp 文件级 static 而非类成员 —— 本机 UBT 报"VS 2022 must be installed"无法跑 UHT，
// 改 .h 类成员会触发 C2143（generated.h 过时）。文件级 static 不需要 UHT。
// 两个面板不会同时打开（同一时刻只会有一个流体面板在视口），用两组独立数组即可。
// 裸指针安全：控件归 WidgetTree 的 UPROPERTY 链持有，只要面板活着控件就不会 GC；
// 面板关闭时数组 Reset 清空。
// 7 列：名字 / 当前容量 / 总容量 / 速度 / 状态 / 选择 / 清空。
static TArray<UTextBlock*> GSelectNameLabels;
static TArray<UTextBlock*> GSelectAmountLabels;
static TArray<UTextBlock*> GSelectCapLabels;
static TArray<UTextBlock*> GSelectRateLabels;
static TArray<UTextBlock*> GSelectStateLabels;
static TArray<UTextBlock*> GSelectRowActionLabels;
static TArray<UButton*>    GSelectRowActionButtons;
static TArray<UButton*>    GSelectRowButtons;
static TArray<UTextBlock*> GStatusNameLabels;
static TArray<UTextBlock*> GStatusAmountLabels;
static TArray<UTextBlock*> GStatusCapLabels;
static TArray<UTextBlock*> GStatusRateLabels;
static TArray<UTextBlock*> GStatusStateLabels;
static TArray<UTextBlock*> GStatusRowActionLabels;

// 1 m³ = 1000 升；原版内部按升(件)记账（wiki.gg/Fluids 实锤）。面板一律以 m³ 对外显示。
static constexpr float FP_ITEMS_PER_M3 = 1000.f;
// ★2026-11-22 #7 用户拍板：当前容量取整数 m³（四舍五入，不要小数点以后）。
static FText FP_FormatM3(int32 Items)
{
    return FText::FromString(FString::Printf(TEXT("%.0f m³"), Items / FP_ITEMS_PER_M3));
}
// 速率：件/分钟 → m³/分钟 = 件/分 ÷ 1000（★2026-11-22 #215 用户要求：按 m³/min 显示）。
// ★2026-11-22 #7 用户拍板：速率也取整数 m³/min（四舍五入）。
static FText FP_FormatRateM3PerMin(float ItemsPerMinute)
{
    return FText::FromString(FString::Printf(TEXT("%.0f m³/min"),
        ItemsPerMinute / FP_ITEMS_PER_M3));
}

// ★2026-11-22 #7 用户拍板：液体云端总容量 = 初始 400 m³，跟随 MAM 研究等级提升。
// 口径：容量轨（EWTUpgradeTrack::Storage）当前等级 × WT_TrackScale（1.10^Lv，与固体容量轨同曲线）
// —— 400 × 1.10^Lv（Lv1=440，Lv16=400×4.595≈1838，Lv20 常规=400×6.727≈2691 m³）。
// 返回 m³ 数；Lv 取 Storage 轨，理由：同为"容量"主题，固体云端配额也走这条轨的曲线。
static float FP_FluidCloudCapacityM3(UWorld* World)
{
    const int32 Lv = WT_GetTrackLevel(World, EWTUpgradeTrack::Storage);
    const float Scale = WT_TrackScale(EWTUpgradeTrack::Storage, Lv, EWTFinalRoute::None);
    return 400.f * Scale;
}

// ★2026-11-22 #7 用户拍板：总容量显示只留一位有效数字、取整数（183→200、1838→2000、
// 15389→20000、100→100、400→400）。算法：数量级 exp=floor(log10(x))，尾数 x/10^exp
// 四舍五入后乘回 10^exp，再按整数输出（保证 100/200/1000/2000/10000/20000 这类形式）。
static FText FP_FormatCapM3(float CapM3)
{
    if (CapM3 <= 0.f)
    {
        return FText::FromString(TEXT("0"));
    }
 // ★2026-11-23：容量基础 400 × 1.10^Lv 会产生零头（2691）。用项目现成的
 // 百位取整 WT_RoundToHundred（储能同款）⇒ 2700，个位十位归零，显示=实际。
    return FText::FromString(FString::Printf(TEXT("%d"),
        WT_RoundToHundred(FMath::RoundToInt(CapM3))));
}

// ★2026-11-22 #213 乱码防御（合并进本轮一起修）：名字卫生检查。
// 返回 true = 坏名字（调用方必须跳过该行，不渲染）；false = 名字可安全显示。
// 判定：空名 / 超长（>48 字符，正常物品名不可能更长）/ 控制字符（<0x20）/
// DEL（0x7F）。CDO 未配置 mDisplayName 时 GetItemName 可能返回垃圾文本，
// 会渲染成"一行中无限叠加的乱码"——所有入面板路径（账本聚合/全量清单）都必须过这关。
static bool FP_IsBadFluidName(UClass* C, FString& OutName)
{
    if (!C)
    {
        return true;
    }
    const FText N = UFGItemDescriptor::GetItemName(C);
    OutName = N.ToString();
    if (OutName.Len() == 0 || OutName.Len() > 48)
    {
        return true;
    }
    for (const TCHAR Ch : OutName)
    {
        if (Ch < 0x20 || Ch == 0x7F)
        {
            return true;   // \n / \r / 其它控制字符 / DEL → 叠加乱码
        }
    }
    return false;
}

static UTextBlock* FP_MakeText(UWidgetTree* Tree, const FText& InText, int32 FontSize,
                               bool bBold, FLinearColor Color)
{
    UTextBlock* T = Tree->ConstructWidget<UTextBlock>();
    T->SetText(InText);
    T->SetFont(FCoreStyle::GetDefaultFontStyle(bBold ? TEXT("Bold") : TEXT("Regular"), FontSize));
    T->SetColorAndOpacity(FSlateColor(Color));
    // ★2026-11-22 #213 多重覆盖根因：365px 窄面板里长文本自动换行成 2-3 行，按钮高度只够 1 行，
    // 后面的行溢出叠到下一行位置 → 渲染成"多重覆盖乱码"。关掉 AutoWrapText，单行显示，超长截断。
    T->SetAutoWrapText(false);
    // UI 文本对齐铁律：所有文本显式左对齐（名称/数量均在行内左起）。
    T->SetJustification(ETextJustify::Left);
    return T;
}

// ★2026-11-22 每 tick 刷新：值真的变了才 SetText（照搬固体站 ISEL_SetTextIfChanged）。
// 无条件每帧 SetText 会让 ScrollBox 反复重新量测/滚动条抖动，且没必要。
static void FP_SetTextIfChanged(UTextBlock* Block, const FText& NewText)
{
    if (Block && !Block->GetText().EqualTo(NewText))
    {
        Block->SetText(NewText);
    }
}

// 字色同理：变了才写（选中/取消切换行文本色）。
static void FP_SetColorIfChanged(UTextBlock* Block, const FLinearColor& Color)
{
    if (Block && !Block->GetColorAndOpacity().GetSpecifiedColor().Equals(Color))
    {
        Block->SetColorAndOpacity(FSlateColor(Color));
    }
}

// ★2026-11-22 【清空】按钮：把某一类液体从云端彻底销毁（液体进不了背包）。
// 液体云端 = 各上传站自有账本 + 原版中央存储两处，两处都要清，否则清了账本原版池里还有、
// 面板下一 tick 又聚合回来。返回销毁总件数。
static int32 FP_ClearFluidFromCloud(UWorld* World, TSubclassOf<UFGItemDescriptor> FluidClass)
{
    if (!World || !FluidClass.Get())
    {
        return 0;
    }
    int32 Removed = 0;
 // ① 各上传站自有账本
    TArray<AActor*> Uploaders;
    UGameplayStatics::GetAllActorsOfClass(World, AWTUpgradeCloudFluidUploader::StaticClass(), Uploaders);
    for (AActor* A : Uploaders)
    {
        if (AWTUpgradeCloudFluidUploader* U = Cast<AWTUpgradeCloudFluidUploader>(A))
        {
            Removed += U->TakeFromLedger(FluidClass, U->GetLedgerAmount(FluidClass));
        }
    }
 // ② 原版中央存储（TryRemove = 销毁，正是"清空"语义）
    if (AFGCentralStorageSubsystem* Sub = AFGCentralStorageSubsystem::Get(World))
    {
        const int32 InPool = Sub->GetNumItemsFromCentralStorage(FluidClass);
        if (InPool > 0)
        {
            Removed += Sub->TryRemoveItemsFromCentralStorage(FluidClass, InPool);
        }
    }
    return Removed;
}

// ★2026-11-22 7 列布局：创建一列固定宽文本（照搬固体站 ISEL_MakeText + SetMinDesiredWidth）。
// MinDesiredWidth 必须在 AddChild/TakeWidget 之后设才生效（TextBlock.cpp:223）。
static UTextBlock* FP_MakeCol(UWidgetTree* Tree, UHorizontalBox* Line, const FText& Text,
                              float Width, ETextJustify::Type Justify, int32 FontSize = 13)
{
    UTextBlock* T = FP_MakeText(Tree, Text, FontSize, false, P_VALUE);
    T->SetJustification(Justify);
    if (UHorizontalBoxSlot* S = Line->AddChildToHorizontalBox(T))
    {
        S->SetPadding(FMargin(4.f, 4.f, 4.f, 4.f));
        S->SetVerticalAlignment(VAlign_Center);
        S->SetHorizontalAlignment(Justify == ETextJustify::Right ? HAlign_Right : HAlign_Left);
        S->SetSize(FSlateChildSize(ESlateSizeRule::Automatic));
    }
    T->SetMinDesiredWidth(Width);
    return T;
}

static UButton* FP_MakeButton(UWidgetTree* Tree, const FText& InText, FLinearColor BgColor,
                              UTextBlock** OutLabel = nullptr)
{
    UButton* B = Tree->ConstructWidget<UButton>();
    B->SetBackgroundColor(BgColor);
    UTextBlock* T = FP_MakeText(Tree, InText, 13, false, P_VALUE);
    B->AddChild(T);
    if (OutLabel)
    {
        *OutLabel = T;
    }
    return B;
}

// 1.0.8AV 标题下行分隔线 —— 与固体面板 ISEL_MakeDivider / 终端面板 MakeDivider 逐字同构
// 显式取引擎 WhiteBrush（默认构造 FSlateBrush 无资源、画出空），染成 P_ACCENT 半透明（线厚靠纵向 padding 3）。
static UBorder* FP_MakeDivider(UWidgetTree* Tree)
{
    UBorder* D = Tree->ConstructWidget<UBorder>();
    D->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
    D->SetBrushColor(FLinearColor(P_ACCENT.R, P_ACCENT.G, P_ACCENT.B, 0.45f));
    D->SetPadding(FMargin(0.f, 3.f));
    return D;
}

// 与固体面板 ISEL_SolidBrush 同款：引擎 WhiteBrush 拷贝 + 染纯色。
static FSlateBrush FP_SolidBrush(const FLinearColor& Tint)
{
    FSlateBrush B;
    if (const FSlateBrush* White = FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")))
    {
        B = *White;
    }
    B.TintColor = FSlateColor(Tint);
    return B;
}

// ★2026-11-22 #215 行按钮高亮：UMG UButton::SetBackgroundColor 只写属性、运行时 Slate
// 用 WidgetStyle 渲染 → 不生效。正解 = TakeWidget() 后拿 SButton 调 SetButtonStyle
// （SButton.h:187，Slate 层运行时改样式）。这里构造样式；调用处拿到 SButton 后应用。
static FButtonStyle FP_MakeRowButtonStyle(const FLinearColor& Normal, const FLinearColor& Hover)
{
    FButtonStyle Style;
    Style.SetNormal(FP_SolidBrush(Normal));
    Style.SetHovered(FP_SolidBrush(Hover));
    Style.SetPressed(FP_SolidBrush(Hover));
    Style.SetDisabled(FP_SolidBrush(Normal));
    Style.SetNormalPadding(FMargin(2.f, 2.f));
    Style.SetPressedPadding(FMargin(2.f, 3.f));
    return Style;
}

// 应用到 UButton（UMG 层 SetStyle 会把 FButtonStyle 拷贝进 UButton 内部 WidgetStyle UPROPERTY，
// 随 UButton 生命周期持久）。
// ★2026-11-22 崩溃修复：旧版走 Slate 层 SButton::SetButtonStyle(&Style) —— 该 API 只存指针
// 不拷贝（SButton.h:294 `const FButtonStyle* Style;`），我们传栈上局部变量地址 →
// 函数返回后栈帧回收 → SButton 持野指针 → 下次 Paint 时 IsResourceObjectValid() 读
// 0xffffffffffffffff 崩（用户实测崩溃栈：SButton::OnPaint→MakeBox→ShouldCull→IsResourceObjectValid）。
// 正解 = 走 UMG 层 UButton::SetStyle(const FButtonStyle&)（Button.h:95），值语义拷贝。
static void FP_ApplyRowButtonStyle(UButton* Btn, const FButtonStyle& Style)
{
    if (!Btn)
    {
        return;
    }
    Btn->SetStyle(Style);
}

// 1.0.8AV 从 UFGGameUI 交互栈摘除本面板（防关面板后 E 交互锁死 / 面板再也打不开）。
// 与 ItemSelectPanel 同款静态辅助；用显式标记做幂等，不靠 IsInViewport()（NativeDestruct 里恒为 false）。
static void WT_FluidUnregisterInteractWidget(UUserWidget* Self, bool& bAlreadyReleased)
{
    if (!Self || bAlreadyReleased)
    {
        return;
    }
    bAlreadyReleased = true;

    if (APlayerController* PC = Self->GetOwningPlayer())
    {
        if (AFGPlayerController* FGP = Cast<AFGPlayerController>(PC))
        {
            if (UFGGameUI* GameUI = FGP->GetGameUI())
            {
                if (GameUI->HasActiveInteractWidget())
                {
                    GameUI->RemoveInteractWidget(Cast<UFGInteractWidget>(Self));
                }
            }
        }
    }
}

// ----------------------------------------------------------------------------

TSharedRef<SWidget> UWTFluidSelectPanelWidget::RebuildWidget()
{
    RootCanvas = WidgetTree->ConstructWidget<UCanvasPanel>();

    RootBorder = WidgetTree->ConstructWidget<UBorder>();
    RootBorder->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
    RootBorder->SetBrushColor(P_BG);
    RootBorder->SetPadding(FMargin(0.f));
    RootBorder->SetClipping(EWidgetClipping::ClipToBounds);

    if (UCanvasPanelSlot* CanvasSlot = RootCanvas->AddChildToCanvas(RootBorder))
    {
        CanvasSlot->SetAnchors(FAnchors(0.5f, 0.5f));
        CanvasSlot->SetAlignment(FVector2D(0.5f, 0.5f));
        CanvasSlot->SetSize(FVector2D(1180.f, 760.f));
    }

    UVerticalBox* Root = WidgetTree->ConstructWidget<UVerticalBox>();

 // ---- title row -----------------------------------------------------------
    UHorizontalBox* TitleRow = WidgetTree->ConstructWidget<UHorizontalBox>();
    TitleText = FP_MakeText(WidgetTree,
        WT_LOCTEXT("FluidPanel_Title", "位面存储站（液体·下载） · 选择流体"), 22, true, P_ACCENT);
    if (UHorizontalBoxSlot* S = TitleRow->AddChildToHorizontalBox(TitleText))
    {
        S->SetPadding(FMargin(2.f, 0.f, 12.f, 0.f));
        S->SetVerticalAlignment(VAlign_Center);
        S->SetSize(FSlateChildSize(ESlateSizeRule::Fill));
    }

    UButton* RefreshButton = FP_MakeButton(WidgetTree, WT_LOCTEXT("Btn_Refresh", "刷新"), P_BTN);
    RefreshButton->OnClicked.AddDynamic(this, &UWTFluidSelectPanelWidget::OnRefreshClicked);
    if (UHorizontalBoxSlot* S = TitleRow->AddChildToHorizontalBox(RefreshButton))
    {
        S->SetPadding(FMargin(4.f, 0.f));
        S->SetVerticalAlignment(VAlign_Center);
    }

    UButton* CloseButton = FP_MakeButton(WidgetTree, WT_LOCTEXT("Btn_Close", "关闭"), P_BTN_SEL);
    CloseButton->OnClicked.AddDynamic(this, &UWTFluidSelectPanelWidget::OnCloseClicked);
    if (UHorizontalBoxSlot* S = TitleRow->AddChildToHorizontalBox(CloseButton))
    {
        S->SetPadding(FMargin(4.f, 0.f));
        S->SetVerticalAlignment(VAlign_Center);
    }
    Root->AddChildToVerticalBox(TitleRow);
    Root->AddChildToVerticalBox(FP_MakeDivider(WidgetTree));   // 1.0.8AV 与固体面板同款标题下分隔线

 // ---- current selection line ----------------------------------------------
    CurrentText = FP_MakeText(WidgetTree, FText::GetEmpty(), 13, false, P_GREEN);
    if (UVerticalBoxSlot* S = Root->AddChildToVerticalBox(CurrentText))
    {
        S->SetPadding(FMargin(2.f, 8.f));
    }

 // ---- fluid rows ------------------------------------------------------------
    FluidListBox = WidgetTree->ConstructWidget<UScrollBox>();
    if (UVerticalBoxSlot* S = Root->AddChildToVerticalBox(FluidListBox))
    {
        S->SetPadding(FMargin(0.f, 4.f));
        S->SetSize(FSlateChildSize(ESlateSizeRule::Fill));
    }

    RootBorder->SetContent(Root);
    if (UBorderSlot* S = Cast<UBorderSlot>(RootBorder->GetContentSlot()))
    {
        S->SetHorizontalAlignment(HAlign_Fill);
        S->SetVerticalAlignment(VAlign_Fill);
        S->SetPadding(FMargin(16.f));   // 1.0.8AV 与固体面板对齐：内边距下沉到内容槽
    }
    return RootCanvas->TakeWidget();
}

void UWTFluidSelectPanelWidget::NativeConstruct()
{
    Super::NativeConstruct();

 // 1.0.8AV 与固体面板/终端面板同一套视口自适应：视口 90% 宽 / 85% 高，上限 1280x820，居中。
 // 两块面板前后脚打开，尺寸公式分叉会让玩家看到忽大忽小。
 // ★2026-11-22 用户拍板：放弃窄面板对齐位面面板（365px 宽导致行错位/乱码叠加），
 //   恢复原大尺寸公式（与固体面板同款）。
    if (RootCanvas && RootCanvas->GetSlots().Num() > 0)
    {
        if (UCanvasPanelSlot* CanvasSlot = Cast<UCanvasPanelSlot>(RootCanvas->GetSlots()[0]))
        {
            FVector2D Viewport(1920.f, 1080.f);
            if (UGameViewportClient* VP = GetWorld() ? GetWorld()->GetGameViewport() : nullptr)
            {
                VP->GetViewportSize(Viewport);
            }
            const float W = FMath::Min(Viewport.X * 0.90f, 1280.f);
            const float H = FMath::Min(Viewport.Y * 0.85f, 820.f);
            CanvasSlot->SetSize(FVector2D(W, H));
            CanvasSlot->SetAnchors(FAnchors(0.5f, 0.5f));
            CanvasSlot->SetAlignment(FVector2D(0.5f, 0.5f));
            CanvasSlot->SetPosition(FVector2D::ZeroVector);
        }
    }

 // 1.0.8AU 诊断：确认面板确实被实例化并拿到了交互目标（按 E 不弹面板时看这行有没有出现）。
    WT_LOGF(TEXT("[fluid-panel] NativeConstruct (downloader=%s)."),
            GetDownloader() ? *GetDownloader()->GetName() : TEXT("<none>"));
    RebuildFluidList();
}

void UWTFluidSelectPanelWidget::NativeTick(const FGeometry& MyGeometry, float InDeltaTime)
{
    Super::NativeTick(MyGeometry, InDeltaTime);

 // 云端是别人在写（上传站持续入账），周期刷新但只在内容变化时才重建行。
    RebuildFluidList();
}

AWTUpgradeCloudFluidDownloader* UWTFluidSelectPanelWidget::GetDownloader() const
{
 // mInteractObject 是原版交互路径开面板时填的目标（Remote_FactoryPanelWidget 同款读法）。
    if (FObjectProperty* OP = CastField<FObjectProperty>(
            UFGInteractWidget::StaticClass()->FindPropertyByName(TEXT("mInteractObject"))))
    {
        UObject* Raw = OP->GetObjectPropertyValue(OP->ContainerPtrToValuePtr<void>(this));
        if (AWTUpgradeCloudFluidDownloader* D = Cast<AWTUpgradeCloudFluidDownloader>(Raw))
        {
            return D;
        }
    }
 // ★2026-11-23 "点选择无效、重建才下载"兜底：重挂原生面板后 mInteractObject 可能为空 ⇒
 // 上面 Cast 失败 ⇒ SelectFluid 直接 return ⇒ 选择锁死。兜底=取玩家脚下最近的下载站
 // （玩家一定是站在要操作的站旁按 E 开的面板）。TActorIterator 在该 ABI 下枚举不到，
 // 用 UGameplayStatics（铁律）。
    UWorld* World = GetWorld();
    if (!World)
    {
        return nullptr;
    }
    APlayerController* PC = GetOwningPlayer();
    const FVector PlayerLoc = PC && PC->GetPawn() ? PC->GetPawn()->GetActorLocation() : FVector::ZeroVector;
    TArray<AActor*> Stations;
    UGameplayStatics::GetAllActorsOfClass(World, AWTUpgradeCloudFluidDownloader::StaticClass(), Stations);
    AWTUpgradeCloudFluidDownloader* Best = nullptr;
    float BestDist = TNumericLimits<float>::Max();
    for (AActor* A : Stations)
    {
        if (AWTUpgradeCloudFluidDownloader* D = Cast<AWTUpgradeCloudFluidDownloader>(A))
        {
            const float Dist = FVector::DistSquared2D(PlayerLoc, D->GetActorLocation());
            if (Dist < BestDist)
            {
                BestDist = Dist;
                Best = D;
            }
        }
    }
    if (Best)
    {
        WT_WARNF(TEXT("[fluid-panel] mInteractObject missing -> fallback nearest downloader '%s'."),
                 *Best->GetName());
    }
    return Best;
}

// ★2026-11-22 每 tick 原地刷新下载站行（文件级 static，不碰 .h）。
// 参数把所有需要的成员从调用方（成员函数内）传进来。
static void FP_RefreshSelectRows(UWorld* World, AWTUpgradeCloudFluidDownloader* Downloader,
    const TArray<TSubclassOf<UFGItemDescriptor>>& CachedFluids,
    const TArray<int32>& CachedAmounts)
{
    const float CapM3 = (World && FP_FluidCloudCapacityM3(World) > 0.f)
        ? FP_FluidCloudCapacityM3(World) : 0.f;
    const TSubclassOf<UFGItemDescriptor> Selected = Downloader ? Downloader->GetSelectedFluid() : nullptr;
    const float DownRate = Downloader ? Downloader->GetDownloadRatePerMinute() : 0.f;
    for (int32 i = 0; i < GSelectNameLabels.Num(); ++i)
    {
        if (!CachedFluids.IsValidIndex(i) || !CachedAmounts.IsValidIndex(i))
        {
            break;
        }
        const bool bSelected = (CachedFluids[i].Get() && CachedFluids[i].Get() == Selected.Get());
        const bool bActive = bSelected && DownRate > 0.f;
        const FText ColName = UFGItemDescriptor::GetItemName(CachedFluids[i]);
        const FText ColAmount = FP_FormatM3(CachedAmounts[i]);
        const FText ColCap = FP_FormatCapM3(CapM3);
        const FText ColRate = bActive ? FP_FormatRateM3PerMin(DownRate) : WT_LOCTEXT("FluidCol_RateNone", "--");
        const FText ColState = bActive ? WT_LOCTEXT("FluidState_Busy", "正在下载") : WT_LOCTEXT("FluidState_Idle", "未下载");
        if (GSelectNameLabels.IsValidIndex(i) && GSelectNameLabels[i])
        {
            FP_SetTextIfChanged(GSelectNameLabels[i], ColName);
            FP_SetColorIfChanged(GSelectNameLabels[i], bSelected ? P_ON_SEL : P_VALUE);
        }
        if (GSelectAmountLabels.IsValidIndex(i) && GSelectAmountLabels[i])
        {
            FP_SetTextIfChanged(GSelectAmountLabels[i], ColAmount);
            FP_SetColorIfChanged(GSelectAmountLabels[i], bSelected ? P_ON_SEL : P_VALUE);
        }
 // ★2026-11-23 选中行高亮（亮青底）时所有列统一用深色字，否则白字亮底看不清。
        if (GSelectCapLabels.IsValidIndex(i) && GSelectCapLabels[i])
        {
            FP_SetTextIfChanged(GSelectCapLabels[i], ColCap);
            FP_SetColorIfChanged(GSelectCapLabels[i], bSelected ? P_ON_SEL : P_LABEL);
        }
        if (GSelectRateLabels.IsValidIndex(i) && GSelectRateLabels[i])
        {
            FP_SetTextIfChanged(GSelectRateLabels[i], ColRate);
            FP_SetColorIfChanged(GSelectRateLabels[i],
                bSelected ? P_ON_SEL : (bActive ? P_GREEN : P_LABEL));
        }
        if (GSelectStateLabels.IsValidIndex(i) && GSelectStateLabels[i])
        {
            FP_SetTextIfChanged(GSelectStateLabels[i], ColState);
            FP_SetColorIfChanged(GSelectStateLabels[i],
                bSelected ? P_ON_SEL : (bActive ? P_GREEN : P_LABEL));
        }
        if (GSelectRowActionLabels.IsValidIndex(i) && GSelectRowActionLabels[i])
        {
            FP_SetTextIfChanged(GSelectRowActionLabels[i],
                bSelected ? WT_LOCTEXT("FluidBtn_Cancel", "取消") : WT_LOCTEXT("FluidBtn_Pick", "选择"));
 // ★字色跟固体站：取消=白字（暗红底）、选择=深字（亮青底）。
            FP_SetColorIfChanged(GSelectRowActionLabels[i],
                bSelected ? P_ON_CANCEL : P_ON_SEL);
        }
        if (GSelectRowActionButtons.IsValidIndex(i) && GSelectRowActionButtons[i])
        {
 // ★按钮底色跟固体站：选择=亮青、取消=暗红。
            const FButtonStyle Style = FP_MakeRowButtonStyle(
                bSelected ? P_BTN_CANCEL : P_BTN_SEL, P_ROW_HOVER);
            FP_ApplyRowButtonStyle(GSelectRowActionButtons[i], Style);
        }
        if (GSelectRowButtons.IsValidIndex(i) && GSelectRowButtons[i])
        {
            const FButtonStyle Style = FP_MakeRowButtonStyle(bSelected ? P_BTN_SEL : P_BTN, P_ROW_HOVER);
            FP_ApplyRowButtonStyle(GSelectRowButtons[i], Style);
        }
    }
}

// ★2026-11-22 每 tick 原地刷新上传站行（只读面板）。
static void FP_RefreshStatusRows(UWorld* World, AWTUpgradeCloudFluidUploader* Uploader,
    const TArray<TSubclassOf<UFGItemDescriptor>>& CachedFluids,
    const TArray<int32>& CachedAmounts)
{
    const float CapM3 = (World && FP_FluidCloudCapacityM3(World) > 0.f)
        ? FP_FluidCloudCapacityM3(World) : 0.f;
    const float UpRate = Uploader ? Uploader->GetUploadRatePerMinute() : 0.f;
    const bool bActive = UpRate > 0.f;
    const FText ColRate = bActive ? FP_FormatRateM3PerMin(UpRate) : WT_LOCTEXT("FluidCol_RateNone", "--");
    const FText ColState = bActive ? WT_LOCTEXT("FluidState_BusyUp", "正在上传") : WT_LOCTEXT("FluidState_IdleUp", "未上传");
    for (int32 i = 0; i < GStatusNameLabels.Num(); ++i)
    {
        if (!CachedFluids.IsValidIndex(i) || !CachedAmounts.IsValidIndex(i))
        {
            break;
        }
        if (GStatusNameLabels.IsValidIndex(i) && GStatusNameLabels[i])
            FP_SetTextIfChanged(GStatusNameLabels[i], UFGItemDescriptor::GetItemName(CachedFluids[i]));
        if (GStatusAmountLabels.IsValidIndex(i) && GStatusAmountLabels[i])
            FP_SetTextIfChanged(GStatusAmountLabels[i], FP_FormatM3(CachedAmounts[i]));
        if (GStatusCapLabels.IsValidIndex(i) && GStatusCapLabels[i])
            FP_SetTextIfChanged(GStatusCapLabels[i], FP_FormatCapM3(CapM3));
        if (GStatusRateLabels.IsValidIndex(i) && GStatusRateLabels[i])
        {
            FP_SetTextIfChanged(GStatusRateLabels[i], ColRate);
            FP_SetColorIfChanged(GStatusRateLabels[i], bActive ? P_GREEN : P_LABEL);
        }
        if (GStatusStateLabels.IsValidIndex(i) && GStatusStateLabels[i])
        {
            FP_SetTextIfChanged(GStatusStateLabels[i], ColState);
            FP_SetColorIfChanged(GStatusStateLabels[i], bActive ? P_GREEN : P_LABEL);
        }
        if (GStatusRowActionLabels.IsValidIndex(i) && GStatusRowActionLabels[i])
        {
            FP_SetColorIfChanged(GStatusRowActionLabels[i], CachedAmounts[i] > 0 ? P_VALUE : P_LABEL);
        }
    }
}


void UWTFluidSelectPanelWidget::RebuildFluidList()
{
    AWTUpgradeCloudFluidDownloader* Downloader = GetDownloader();
    // ★2026-11-22 #7 修正：World 在下方聚合块内声明会出作用域（状态行/行列表还要用）。
    UWorld* World = GetWorld();

 // ---- ① 聚合我们自己的液态账本云（所有云端流体上传站的 mFluidLedger） -------
 // ② 再并入原版中央存储里的流体（下载站取货先查原版池，合并计数保持一致）。
    TMap<TSubclassOf<UFGItemDescriptor>, int32> Aggregate;

    if (World)
    {
        // ★2026-11-22 #7 容量读不到根因：TActorIterator 在该 ABI 下枚举不到上传站，
        // mFluidLedger（真实账本）读不到 → 容量恒显示 0。换 UGameplayStatics 枚举（铁律）。
        TArray<AActor*> FluidStations;
        UGameplayStatics::GetAllActorsOfClass(World, AWTUpgradeCloudFluidUploader::StaticClass(), FluidStations);
        for (AActor* StActor : FluidStations)
        {
            AWTUpgradeCloudFluidUploader* Station = Cast<AWTUpgradeCloudFluidUploader>(StActor);
            if (!Station)
            {
                continue;
            }
            for (const FItemAmount& IA : Station->GetFluidLedger())
            {
                if (IA.ItemClass.Get() == nullptr || IA.Amount <= 0)
                {
                    continue;
                }
                // ★2026-11-22 #213 账本路径同样过名字卫生（乱码源可能在这条路上）。
                FString LedgerName;
                if (FP_IsBadFluidName(IA.ItemClass.Get(), LedgerName))
                {
                    WT_WARNF(TEXT("[fluid-panel] skip ledger class '%s' (bad name '%s')"),
                             *IA.ItemClass->GetName(), *LedgerName);
                    continue;
                }
                Aggregate.FindOrAdd(IA.ItemClass) += IA.Amount;
            }
        }

        if (AFGCentralStorageSubsystem* Sub = AFGCentralStorageSubsystem::Get(World))
        {
            TArray<FItemAmount> CloudItems;
            Sub->GetAllItemsFromCentralStorage(CloudItems);
            for (const FItemAmount& IA : CloudItems)
            {
                if (IA.ItemClass.Get() == nullptr || IA.Amount <= 0)
                {
                    continue;
                }
                // ★2026-11-22 #213 原版中央存储路径同样过名字卫生。
                FString PoolName;
                if (FP_IsBadFluidName(IA.ItemClass.Get(), PoolName))
                {
                    WT_WARNF(TEXT("[fluid-panel] skip central-storage class '%s' (bad name '%s')"),
                             *IA.ItemClass->GetName(), *PoolName);
                    continue;
                }
                const EResourceForm Form = UFGItemDescriptor::GetForm(IA.ItemClass);
                if (Form == EResourceForm::RF_LIQUID || Form == EResourceForm::RF_GAS)
                {
                    Aggregate.FindOrAdd(IA.ItemClass) += IA.Amount;
                }
            }
        }
    }

 // ---- 1.1.x：补一路全量流体清单，保证面板永远有选项可点 -------------------
 // 液体只记在上传站自己的账本、从不进原版池（WT_MigrateLedgerToPool 从未被调用），
 // 所以上面的聚合完全依赖能枚举到账本 + 原版池里的液体。一旦云端暂时没货，或
 // TActorIterator 在该 ABI 下枚举不到上传站，CachedFluids 就会是空的 → 面板一条
 // 选项都没有、玩家"没有选项可点"。这里比照固体下载站列全部物品的口径，用
 // TObjectIterator<UClass> 把所有 RF_LIQUID / RF_GAS 描述符都列进来：上面聚到
 // 货的沿用存量、没货的记 0。玩家随时能先选中想下的流体，货一到就自动开始下载。
    for (TObjectIterator<UClass> It; It; ++It)
    {
        UClass* C = *It;
        if (!C || C == UFGItemDescriptor::StaticClass())
        {
            continue;
        }
        if (!C->IsChildOf(UFGItemDescriptor::StaticClass()))
        {
            continue;
        }
        if (C->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
        {
            continue;
        }
        if (C->IsChildOf(UFGBuildingDescriptor::StaticClass()))
        {
            continue;
        }
        const EResourceForm Form = UFGItemDescriptor::GetForm(C);
        if (Form != EResourceForm::RF_LIQUID && Form != EResourceForm::RF_GAS)
        {
            continue;
        }
        if (UFGItemDescriptor::GetItemName(C).IsEmpty())
        {
            continue;
        }
        // ★2026-11-22 #213 乱码自检：名字卫生统一走公共函数 FP_IsBadFluidName
        //（空名/超长>48/控制字符/DEL 全部拦下，账本路径与全量清单同一把关口径）。
        FString FluidName;
        if (FP_IsBadFluidName(C, FluidName))
        {
            WT_WARNF(TEXT("[fluid-panel] skip class '%s' (name=%d chars)"),
                     *C->GetName(), FluidName.Len());
            continue;
        }
        Aggregate.FindOrAdd(C);   // 新类默认 0；已有类不动（保留上面聚合到的真实存量）
    }

 // ---- 落到并行数组（CachedFluids / CachedAmounts） -------------------------
    CachedFluids.Reset();
    CachedAmounts.Reset();
    for (const TPair<TSubclassOf<UFGItemDescriptor>, int32>& Pair : Aggregate)
    {
        CachedFluids.Add(Pair.Key);
        CachedAmounts.Add(Pair.Value);
    }

 // ---- 状态行（选型 + 下载速度）每帧刷新，不受下面行列表签名守卫影响 -------
 // 速率是滑动窗口读数、每 tick 都变；若放进守卫之后，签名只含选型/库存就会
 // 卡住首帧的 0，永远刷不成真值。
    if (CurrentText)
    {
        if (!Downloader)
        {
            CurrentText->SetText(WT_LOCTEXT("FluidPanel_NoTarget",
                "请在云端液态下载站上打开本面板。"));
        }
        else if (CachedFluids.Num() == 0)
        {
            CurrentText->SetText(WT_LOCTEXT("FluidPanel_NoFluids",
                "云端暂无流体。请将云端流体上传站接入管道。"));
        }
        else
        {
 // ★2026-11-22 用户拍板：状态行不再显示"全部流体总量"（那是所有流体相加，容易误读成
 // 某一种流体超限）。容量是【每种流体独立】的，具体数字看每一行；状态行只给单种上限。
            const float CapM3 = (World && FP_FluidCloudCapacityM3(World) > 0.f)
                ? FP_FluidCloudCapacityM3(World) : 0.f;
            const TSubclassOf<UFGItemDescriptor> Sel = Downloader->GetSelectedFluid();
            const FText CurrentFmt = WT_LOCTEXT("FluidPanel_CurrentFmt5",
                "当前：{0}  |  下载速度：{1}  |  单种上限：{2} m³");
            CurrentText->SetText(FText::Format(CurrentFmt,
                Sel ? UFGItemDescriptor::GetItemName(Sel)
                    : WT_LOCTEXT("FluidPanel_None", "<未选择>"),
                FP_FormatRateM3PerMin(Downloader->GetDownloadRatePerMinute()),
                FP_FormatCapM3(CapM3)));
        }
    }

 // ---- signature guard -------------------------------------------------------
// ★2026-11-22 乱码根治：Sig 只哈希【流体类列表】，绝不哈希数量、也不哈希选中项。
// 旧版把 CachedAmounts / 选中项也哈希进 Sig → 每帧或每次点选都 ClearChildren + 全量重建
// 行 UI → Slate 行按钮反复销毁/创建 → 文字闪烁叠加=乱码 + SButton 野指针崩溃。
// 现在：类列表不变 ⇒ 行 UI 一次建好永不重建；数量/占比/选中态全走 RefreshFluidRows
// 原地 SetTextIfChanged / SetStyle（"每 tick 刷新"），既实时又不碰 Slate 控件树。
    uint32 Sig = 0;
    for (const TSubclassOf<UFGItemDescriptor>& C : CachedFluids)
    {
        Sig = HashCombine(Sig, PointerHash(C.Get()));
    }
    if (Sig == CachedSig && FluidListBox && FluidListBox->GetChildrenCount() > 0)
    {
 // 每 tick 原地刷数量/占比/选择态（不重建 UI）。
        FP_RefreshSelectRows(World, Downloader, CachedFluids, CachedAmounts);
        return;
    }
    CachedSig = Sig;

 // 自检加固：下面每条分支都会用 CurrentText->SetText，而原来只判了 FluidListBox ——
 // 两个成员同在某次 RebuildWidget 里创建，一起判掉更稳。
    if (!FluidListBox || !CurrentText)
    {
        return;
    }
    FluidListBox->ClearChildren();
 // ★缓存行控件与列表同步清空（重建时重新 Add）。
    GSelectNameLabels.Reset();
    GSelectAmountLabels.Reset();
    GSelectCapLabels.Reset();
    GSelectRateLabels.Reset();
    GSelectStateLabels.Reset();
    GSelectRowActionLabels.Reset();
    GSelectRowActionButtons.Reset();
    GSelectRowButtons.Reset();

 // 状态行（选型 + 速率 / 空态文案）已在签名守卫之前统一刷新，这里只管行列表。
    if (!Downloader || CachedFluids.Num() == 0)
    {
        return;
    }
    const TSubclassOf<UFGItemDescriptor> Selected = Downloader->GetSelectedFluid();

 // 自检加固：CachedFluids / CachedAmounts 是并行数组（上面一起 Reset、一起 Add，必然等长），
 // 取二者较小值把只在一边 continue的潜在越界隐患一次性钉死。
    const int32 RowCount = FMath::Min(CachedFluids.Num(), CachedAmounts.Num());

 // ★2026-11-22 乱码/无图标诊断：低频（签名变化时）把每行类名 + 名字 + 图标状态打一条，
 // 用户截图「无限叠加乱码」时用这条日志一锤定音是哪些类、名字是什么。
    static int32 GDiagCount = 0;
    if (++GDiagCount % 8 == 0)
    {
        FString Diag;
        for (int32 di = 0; di < FMath::Min(RowCount, 30); ++di)
        {
            if (di > 0) Diag += TEXT(" | ");
            UClass* DC = CachedFluids[di].Get();
            Diag += FString::Printf(TEXT("%s('%s'%s)"),
                DC ? *DC->GetName() : TEXT("NULL"),
                DC ? *UFGItemDescriptor::GetItemName(DC).ToString() : TEXT("?"),
                (DC && UFGItemDescriptor::GetSmallIcon(DC)) ? TEXT("icon") : TEXT("noicon"));
        }
        WT_WARNF(TEXT("[fluid-panel] diag %d row(s): %s"), RowCount, *Diag);
    }

    for (int32 i = 0; i < RowCount; ++i)
    {
        const bool bSelected = (CachedFluids[i] == Selected);
        const float CapM3 = (World && FP_FluidCloudCapacityM3(World) > 0.f)
            ? FP_FluidCloudCapacityM3(World) : 0.f;

 // ★2026-11-22 #215 每行左侧加流体小图标（与固体面板同口径：UFGItemDescriptor::GetSmallIcon）。
 // 显式 FSlateBrush + SetImageSize（不靠贴图原生尺寸，否则大图标撑爆行 —— Remote_FactoryPanelWidget 踩过的坑）。
        UImage* RowIcon = WidgetTree->ConstructWidget<UImage>();
        {
            FSlateBrush Brush;
            Brush.SetImageSize(FVector2D(24.f, 24.f));
            if (UTexture2D* Tex = UFGItemDescriptor::GetSmallIcon(CachedFluids[i]))
            {
                Brush.SetResourceObject(Tex);
            }
            RowIcon->SetBrush(Brush);
        }

 // 行内容：图标 + 文本 放进 HorizontalBox，整行包 UButton（点击选型 + 悬停高亮）。
 // ★2026-11-22 布局混乱根因：RowLabel 设 Fill 在窄面板里横向撑满 + 无换行超长文本
 //   → 行高被撑成巨大色块（RGB 240,248,252 高亮青=选中行按钮）。固体面板正常做法：
 //   标签全 Automatic，末尾加弹性占位 Fill 撑剩余宽度。这里照搬同口径。
        UHorizontalBox* RowLine = WidgetTree->ConstructWidget<UHorizontalBox>();
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(RowIcon))
        {
            S->SetPadding(FMargin(8.f, 5.f, 6.f, 5.f));
            S->SetVerticalAlignment(VAlign_Center);
            S->SetHorizontalAlignment(HAlign_Left);
            S->SetSize(FSlateChildSize(ESlateSizeRule::Automatic));
        }
 // ★2026-11-22 7 列布局：名字 / 当前容量 / 总容量 / 速度 / 状态（各固定宽，严格对齐）。
        const FText ColName = UFGItemDescriptor::GetItemName(CachedFluids[i]);
        const FText ColAmount = FP_FormatM3(CachedAmounts[i]);
        const FText ColCap = FP_FormatCapM3(CapM3);
        UTextBlock* NameLabel = FP_MakeCol(WidgetTree, RowLine, ColName, FP_COL_NAME, ETextJustify::Left);
        UTextBlock* AmountLabel = FP_MakeCol(WidgetTree, RowLine, ColAmount, FP_COL_AMOUNT, ETextJustify::Left);
        UTextBlock* CapLabel = FP_MakeCol(WidgetTree, RowLine, ColCap, FP_COL_CAP, ETextJustify::Left);
        UTextBlock* RateLabel = FP_MakeCol(WidgetTree, RowLine, WT_LOCTEXT("FluidCol_RateNone", "--"), FP_COL_RATE, ETextJustify::Right);
        UTextBlock* StateLabel = FP_MakeCol(WidgetTree, RowLine, WT_LOCTEXT("FluidState_Idle", "未下载"), FP_COL_STATE, ETextJustify::Right);
 // 弹性占位：自动撑满行内剩余宽度（选择/清空按钮仍贴右）。
        UBorder* RowSpacer = WidgetTree->ConstructWidget<UBorder>();
        RowSpacer->SetPadding(FMargin(0.f));
        RowSpacer->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
        RowSpacer->SetBrushColor(FLinearColor::Transparent);
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(RowSpacer))
        {
            S->SetSize(FSlateChildSize(ESlateSizeRule::Fill));
        }

 // ★2026-11-22 行尾【选择/取消】双态按钮（照搬固体站列⑥：选中后再点=取消）。
 // 统一走 SelectFluid(RowIndex) 入口，由它按"是否已选中本行"分流选择/取消。
        UTextBlock* ActionLabel = nullptr;
        UButton* ActionButton = FP_MakeButton(WidgetTree,
            bSelected ? WT_LOCTEXT("FluidBtn_Cancel", "取消") : WT_LOCTEXT("FluidBtn_Pick", "选择"),
            bSelected ? P_BTN_CANCEL : P_BTN_SEL, &ActionLabel);   // ★高亮：选择=亮青 / 取消=暗红（固体站同款）
        if (ActionLabel)
        {
            ActionLabel->SetColorAndOpacity(FSlateColor(bSelected ? P_ON_CANCEL : P_ON_SEL));
            ActionLabel->SetMinDesiredWidth(FP_COL_ACTION_BTN);   // ★放大按钮（固体站同款：字标签撑宽）
            ActionLabel->SetJustification(ETextJustify::Center);   // ★文字居中
        }
        if (UButtonSlot* BtnSlot = Cast<UButtonSlot>(ActionButton->GetContentSlot()))
        {
            BtnSlot->SetPadding(FMargin(10.f, 6.f, 10.f, 6.f));   // 按钮内部留白，视觉更大
        }
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(ActionButton))
        {
            S->SetPadding(FMargin(4.f, 2.f, 4.f, 2.f));
            S->SetVerticalAlignment(VAlign_Center);
            S->SetSize(FSlateChildSize(ESlateSizeRule::Automatic));
        }

 // ★2026-11-22 行尾【清空】按钮（液体进不了背包 ⇒ 销毁该行一类，照固体站列⑦但语义=清空）。
        UTextBlock* ClearLabel = nullptr;
        UButton* ClearButton = FP_MakeButton(WidgetTree,
            WT_LOCTEXT("FluidBtn_Clear", "清空"), P_BTN_CLEAR, &ClearLabel);   // ★高亮：深绿（固体站转移键同款）
        if (ClearLabel) { ClearLabel->SetMinDesiredWidth(FP_COL_ACTION_BTN); ClearLabel->SetJustification(ETextJustify::Center); }  // ★放大+居中
        if (UButtonSlot* BtnSlot = Cast<UButtonSlot>(ClearButton->GetContentSlot()))
        {
            BtnSlot->SetPadding(FMargin(10.f, 6.f, 10.f, 6.f));
        }
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(ClearButton))
        {
            S->SetPadding(FMargin(4.f, 2.f, 4.f, 2.f));
            S->SetVerticalAlignment(VAlign_Center);
            S->SetSize(FSlateChildSize(ESlateSizeRule::Automatic));
        }

        UButton* RowButton = WidgetTree->ConstructWidget<UButton>();
        // ★2026-11-22 #215 高亮：Slate 样式（FButtonStyle）接管 Normal/Hovered/Pressed 纯色。
        const FButtonStyle RowStyle = FP_MakeRowButtonStyle(
            bSelected ? P_BTN_SEL : P_BTN, P_ROW_HOVER);
        FP_ApplyRowButtonStyle(RowButton, RowStyle);
        if (UButtonSlot* RowSlot = Cast<UButtonSlot>(RowButton->AddChild(RowLine)))
        {
            RowSlot->SetHorizontalAlignment(HAlign_Fill);
            RowSlot->SetVerticalAlignment(VAlign_Center);
            RowSlot->SetPadding(FMargin(0.f));
        }

 // UMG 的 OnClicked 是动态多播、带不了参数 —— 直达底层 Slate SButton 装闭包（行序号按值捕获）。
 // ★2026-11-22 行点击 / 选择按钮 走同一入口 SelectFluid（toggle 选择/取消）。
        const int32 RowIndex = i;
        RowButton->TakeWidget();
        if (TSharedPtr<SWidget> Cached = RowButton->GetCachedWidget())
        {
            if (TSharedPtr<SButton> SlateButton = StaticCastSharedPtr<SButton>(Cached))
            {
 // ★整行点击不触发任何业务逻辑（只保留 Slate hover 高亮）；
 // 【选择/取消】由行尾按钮负责，避免点整行误触发下载选择。
                SlateButton->SetOnClicked(FOnClicked::CreateLambda([]() -> FReply { return FReply::Unhandled(); }));
            }
        }
        ActionButton->TakeWidget();
        if (TSharedPtr<SWidget> Cached = ActionButton->GetCachedWidget())
        {
            if (TSharedPtr<SButton> SlateButton = StaticCastSharedPtr<SButton>(Cached))
            {
                SlateButton->SetOnClicked(FOnClicked::CreateLambda([this, RowIndex]() -> FReply
                {
                    SelectFluid(RowIndex);   // 与整行点击同一入口
                    return FReply::Handled();
                }));
            }
        }
        ClearButton->TakeWidget();
        if (TSharedPtr<SWidget> Cached = ClearButton->GetCachedWidget())
        {
            if (TSharedPtr<SButton> SlateButton = StaticCastSharedPtr<SButton>(Cached))
            {
                SlateButton->SetOnClicked(FOnClicked::CreateLambda([this, RowIndex]() -> FReply
                {
                    // 【清空】：销毁该行一类液体（液体进不了背包）。内联逻辑，不新增成员函数。
                    if (CachedFluids.IsValidIndex(RowIndex) && CachedFluids[RowIndex].Get())
                    {
                        UWorld* W = GetWorld();
                        const TSubclassOf<UFGItemDescriptor> F = CachedFluids[RowIndex];
                        const int32 Removed = FP_ClearFluidFromCloud(W, F);
                        if (AWTUpgradeCloudFluidDownloader* Dl = GetDownloader())
                        {
                            if (Dl->GetSelectedFluid().Get() == F.Get()) { Dl->SetSelectedFluid(nullptr); }
                        }
                        WT_WARNF(TEXT("[fluid-panel] clear '%s' removed %d item(s)."), *F->GetName(), Removed);
                        FP_RefreshSelectRows(W, GetDownloader(), CachedFluids, CachedAmounts);
                        RebuildFluidList();
                    }
                    return FReply::Handled();
                }));
            }
        }

 // ★缓存行控件：NativeTick 每 tick 原地刷新文本/按钮态，不 ClearChildren 重建。
        GSelectNameLabels.Add(NameLabel);
        GSelectNameLabels.Last()->SetColorAndOpacity(FSlateColor(bSelected ? P_ON_SEL : P_VALUE));
        GSelectAmountLabels.Add(AmountLabel);
        GSelectCapLabels.Add(CapLabel);
        GSelectRateLabels.Add(RateLabel);
        GSelectStateLabels.Add(StateLabel);
        GSelectRowActionLabels.Add(ActionLabel);
        GSelectRowActionButtons.Add(ActionButton);
        GSelectRowButtons.Add(RowButton);

 // ★行间距：插入透明 spacer 把每一行隔开（用户要求"单独隔离开"）。
        UBorder* RowGap = WidgetTree->ConstructWidget<UBorder>();
        RowGap->SetPadding(FMargin(0.f, FP_ROW_GAP * 0.5f, 0.f, FP_ROW_GAP * 0.5f));
        RowGap->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
        RowGap->SetBrushColor(FLinearColor::Transparent);
        FluidListBox->AddChild(RowGap);
        FluidListBox->AddChild(RowButton);
    }
}


void UWTFluidSelectPanelWidget::SelectFluid(int32 Index)
{
    if (!CachedFluids.IsValidIndex(Index))
    {
        return;
    }
    AWTUpgradeCloudFluidDownloader* Downloader = GetDownloader();
    if (!Downloader)
    {
        return;
    }
 // ★2026-11-22 双态选择：点已选中的行 = 取消（mSelectedFluidClass 置空 ⇒ 下载站不下载）；
 // 点未选中/别的行 = 选中它（照搬固体站 OnRowAction 的 toggle 语义）。
    if (Downloader->GetSelectedFluid().Get() == CachedFluids[Index].Get())
    {
        Downloader->SetSelectedFluid(nullptr);
    }
    else
    {
        Downloader->SetSelectedFluid(CachedFluids[Index]);
    }
 // ★不再重建行（重建=乱码/崩溃根源）：原地刷按钮文字/行高亮 + 状态行。
    FP_RefreshSelectRows(GetWorld(), Downloader, CachedFluids, CachedAmounts);
    RebuildFluidList();   // 只更新状态行文本（Sig 不变 ⇒ 走上面的早退分支）
}

void UWTFluidSelectPanelWidget::OnRefreshClicked()
{
    CachedSig = 0;   // 强制下个 Tick 全量重建
    RebuildFluidList();
}

void UWTFluidSelectPanelWidget::SetInputMode_Implementation()
{
 // 1.0.8AV 输入接管（根治开面板后鼠标转视角、键盘动角色）。
 // UFGInteractWidget::SetInputMode 是 BlueprintNativeEvent，SML 桩 _Implementation 为空；
 // 原版面板在蓝图里实现了它（GameAndUI + 光标 + 锁视角/移动）。我们是纯 C++ 面板，
 // 不覆写就什么都没做 ⇒ 输入模式仍是游戏态。游戏在 PushWidget 后会调它，这里接管。
    APlayerController* PC = GetOwningPlayer();
    if (!PC)
    {
        return;
    }
    FInputModeGameAndUI InputMode;
    InputMode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
    InputMode.SetHideCursorDuringCapture(false);
    if (TSharedPtr<SWidget> SlateWidget = TakeWidget())
    {
        InputMode.SetWidgetToFocus(SlateWidget.ToSharedRef());
    }
    PC->SetInputMode(InputMode);
    PC->bShowMouseCursor = true;
 // 必须用 Reset 而非 Set(false)：Controller.h 里 SetIgnore* 是计数式叠加，对不上就关面板后角色卡死。
    PC->ResetIgnoreLookInput(); PC->SetIgnoreLookInput(true);
    PC->ResetIgnoreMoveInput(); PC->SetIgnoreMoveInput(true);
}

void UWTFluidSelectPanelWidget::OnCloseClicked()
{
 // 1.0.8AV 与 SetInputMode_Implementation 严格对称：① 先摘交互栈（防 E 锁死）
 // ② 再还原输入模式（GameOnly + 隐光标 + Reset* 解除视角/移动锁定）③ 最后 RemoveFromParent。
    WT_FluidUnregisterInteractWidget(this, bInputRestoredBySelf);

    if (APlayerController* PC = GetOwningPlayer())
    {
        FInputModeGameOnly InputMode;
        PC->SetInputMode(InputMode);
        PC->bShowMouseCursor = false;
        PC->ResetIgnoreLookInput();
        PC->ResetIgnoreMoveInput();
    }
 // 标记已主动还原：随后 RemoveFromParent() 触发的 NativeDestruct 可能被 Slate 延后到下一帧，
 // 那份晚到的还原会覆盖刚打开的原版背包的 GameAndUI + 光标 ⇒ 背包丢光标。已还原就不再重复。
    bInputRestoredBySelf = true;
    RemoveFromParent();
}

void UWTFluidSelectPanelWidget::NativeDestruct()
{
 // 1.0.8AV 对称还原兜底（ESC 关面板 / 游戏摘栈 / 看门狗拆毁都走这里）。
 // 未走过 OnCloseClicked（bInputRestoredBySelf 仍 false）才执行，避免覆盖随后打开的原版背包。
    if (!bInputRestoredBySelf)
    {
        WT_FluidUnregisterInteractWidget(this, bInputRestoredBySelf);
        if (APlayerController* PC = GetOwningPlayer())
        {
            FInputModeGameOnly InputMode;
            PC->SetInputMode(InputMode);
            PC->bShowMouseCursor = false;
            PC->ResetIgnoreLookInput();
            PC->ResetIgnoreMoveInput();
        }
    }
    Super::NativeDestruct();
}

// ----------------------------------------------------------------------------
// 云端液态上传站 · 只读状态面板（1.0.8AU：替代不适配的原版位面存储站 UMG 面板）
// ----------------------------------------------------------------------------

TSharedRef<SWidget> UWTFluidStatusPanelWidget::RebuildWidget()
{
    RootCanvas = WidgetTree->ConstructWidget<UCanvasPanel>();

    RootBorder = WidgetTree->ConstructWidget<UBorder>();
    RootBorder->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
    RootBorder->SetBrushColor(P_BG);
    RootBorder->SetPadding(FMargin(0.f));
    RootBorder->SetClipping(EWidgetClipping::ClipToBounds);

    if (UCanvasPanelSlot* CanvasSlot = RootCanvas->AddChildToCanvas(RootBorder))
    {
        CanvasSlot->SetAnchors(FAnchors(0.5f, 0.5f));
        CanvasSlot->SetAlignment(FVector2D(0.5f, 0.5f));
        CanvasSlot->SetSize(FVector2D(1180.f, 760.f));
    }

    UVerticalBox* Root = WidgetTree->ConstructWidget<UVerticalBox>();

 // ---- title row -----------------------------------------------------------
    UHorizontalBox* TitleRow = WidgetTree->ConstructWidget<UHorizontalBox>();
    TitleText = FP_MakeText(WidgetTree,
        WT_LOCTEXT("FluidStatus_Title", "位面存储站（液体·上传） · 云端流体状态"), 22, true, P_ACCENT);
    if (UHorizontalBoxSlot* S = TitleRow->AddChildToHorizontalBox(TitleText))
    {
        S->SetPadding(FMargin(2.f, 0.f, 12.f, 0.f));
        S->SetVerticalAlignment(VAlign_Center);
        S->SetSize(FSlateChildSize(ESlateSizeRule::Fill));
    }

    UButton* CloseButton = FP_MakeButton(WidgetTree, WT_LOCTEXT("Btn_Close", "关闭"), P_BTN_SEL);
    CloseButton->OnClicked.AddDynamic(this, &UWTFluidStatusPanelWidget::OnCloseClicked);
    if (UHorizontalBoxSlot* S = TitleRow->AddChildToHorizontalBox(CloseButton))
    {
        S->SetPadding(FMargin(4.f, 0.f));
        S->SetVerticalAlignment(VAlign_Center);
    }
    Root->AddChildToVerticalBox(TitleRow);
    Root->AddChildToVerticalBox(FP_MakeDivider(WidgetTree));   // 1.0.8AV 与固体面板同款标题下分隔线

 // ---- current selection / hint line ---------------------------------------
    CurrentText = FP_MakeText(WidgetTree, FText::GetEmpty(), 13, false, P_GREEN);
    if (UVerticalBoxSlot* S = Root->AddChildToVerticalBox(CurrentText))
    {
        S->SetPadding(FMargin(2.f, 8.f));
    }

 // ---- fluid rows ----------------------------------------------------------
    FluidListBox = WidgetTree->ConstructWidget<UScrollBox>();
    if (UVerticalBoxSlot* S = Root->AddChildToVerticalBox(FluidListBox))
    {
        S->SetPadding(FMargin(0.f, 4.f));
        S->SetSize(FSlateChildSize(ESlateSizeRule::Fill));
    }

    RootBorder->SetContent(Root);
    if (UBorderSlot* S = Cast<UBorderSlot>(RootBorder->GetContentSlot()))
    {
        S->SetHorizontalAlignment(HAlign_Fill);
        S->SetVerticalAlignment(VAlign_Fill);
        S->SetPadding(FMargin(16.f));   // 1.0.8AV 与固体面板对齐：内边距下沉到内容槽
    }
    return RootCanvas->TakeWidget();
}

void UWTFluidStatusPanelWidget::NativeConstruct()
{
    Super::NativeConstruct();

 // 1.0.8AV 与固体面板/终端面板同一套视口自适应：视口 90% 宽 / 85% 高，上限 1280x820，居中。
 // ★2026-11-22 用户拍板：放弃窄面板对齐位面面板（365px 宽导致行错位/乱码叠加），
 //   恢复原大尺寸公式（与固体面板同款）。
    if (RootCanvas && RootCanvas->GetSlots().Num() > 0)
    {
        if (UCanvasPanelSlot* CanvasSlot = Cast<UCanvasPanelSlot>(RootCanvas->GetSlots()[0]))
        {
            FVector2D Viewport(1920.f, 1080.f);
            if (UGameViewportClient* VP = GetWorld() ? GetWorld()->GetGameViewport() : nullptr)
            {
                VP->GetViewportSize(Viewport);
            }
            const float W = FMath::Min(Viewport.X * 0.90f, 1280.f);
            const float H = FMath::Min(Viewport.Y * 0.85f, 820.f);
            CanvasSlot->SetSize(FVector2D(W, H));
            CanvasSlot->SetAnchors(FAnchors(0.5f, 0.5f));
            CanvasSlot->SetAlignment(FVector2D(0.5f, 0.5f));
            CanvasSlot->SetPosition(FVector2D::ZeroVector);
        }
    }

    WT_LOGF(TEXT("[fluid-status] NativeConstruct (uploader=%s)."),
            GetUploader() ? *GetUploader()->GetName() : TEXT("<none>"));
    RebuildFluidList();
}

void UWTFluidStatusPanelWidget::NativeTick(const FGeometry& MyGeometry, float InDeltaTime)
{
    Super::NativeTick(MyGeometry, InDeltaTime);
    RebuildFluidList();
}

AWTUpgradeCloudFluidUploader* UWTFluidStatusPanelWidget::GetUploader() const
{
    if (FObjectProperty* OP = CastField<FObjectProperty>(
            UFGInteractWidget::StaticClass()->FindPropertyByName(TEXT("mInteractObject"))))
    {
        UObject* Raw = OP->GetObjectPropertyValue(OP->ContainerPtrToValuePtr<void>(this));
        return Cast<AWTUpgradeCloudFluidUploader>(Raw);
    }
    return nullptr;
}

void UWTFluidStatusPanelWidget::RebuildFluidList()
{
    AWTUpgradeCloudFluidUploader* Uploader = GetUploader();
    // ★2026-11-22 #7 修正：World 在下方聚合块内声明会出作用域（状态行/行列表还要用）。
    UWorld* World = GetWorld();

 // 聚合我们自己的液态账本云（所有上传站的 mFluidLedger）+ 原版中央存储里的流体（合并计数）。
    TMap<TSubclassOf<UFGItemDescriptor>, int32> Aggregate;
    if (World)
    {
        // ★2026-11-22 #7 容量读不到根因：TActorIterator 在该 ABI 下枚举不到上传站，
        // mFluidLedger（真实账本）读不到 → 容量恒显示 0。换 UGameplayStatics 枚举（铁律）。
        TArray<AActor*> FluidStations;
        UGameplayStatics::GetAllActorsOfClass(World, AWTUpgradeCloudFluidUploader::StaticClass(), FluidStations);
        for (AActor* StActor : FluidStations)
        {
            AWTUpgradeCloudFluidUploader* Station = Cast<AWTUpgradeCloudFluidUploader>(StActor);
            if (!Station)
            {
                continue;
            }
            for (const FItemAmount& IA : Station->GetFluidLedger())
            {
                if (IA.ItemClass.Get() == nullptr || IA.Amount <= 0)
                {
                    continue;
                }
                // ★2026-11-22 #213 账本路径同样过名字卫生（乱码源可能在这条路上）。
                FString LedgerName;
                if (FP_IsBadFluidName(IA.ItemClass.Get(), LedgerName))
                {
                    WT_WARNF(TEXT("[fluid-status] skip ledger class '%s' (bad name '%s')"),
                             *IA.ItemClass->GetName(), *LedgerName);
                    continue;
                }
                Aggregate.FindOrAdd(IA.ItemClass) += IA.Amount;
            }
        }

        if (AFGCentralStorageSubsystem* Sub = AFGCentralStorageSubsystem::Get(World))
        {
            TArray<FItemAmount> CloudItems;
            Sub->GetAllItemsFromCentralStorage(CloudItems);
            for (const FItemAmount& IA : CloudItems)
            {
                if (IA.ItemClass.Get() == nullptr || IA.Amount <= 0)
                {
                    continue;
                }
                // ★2026-11-22 #213 原版中央存储路径同样过名字卫生。
                FString PoolName;
                if (FP_IsBadFluidName(IA.ItemClass.Get(), PoolName))
                {
                    WT_WARNF(TEXT("[fluid-status] skip central-storage class '%s' (bad name '%s')"),
                             *IA.ItemClass->GetName(), *PoolName);
                    continue;
                }
                const EResourceForm Form = UFGItemDescriptor::GetForm(IA.ItemClass);
                if (Form == EResourceForm::RF_LIQUID || Form == EResourceForm::RF_GAS)
                {
                    Aggregate.FindOrAdd(IA.ItemClass) += IA.Amount;
                }
            }
        }
    }

    CachedFluids.Reset();
    CachedAmounts.Reset();
    for (const TPair<TSubclassOf<UFGItemDescriptor>, int32>& Pair : Aggregate)
    {
        CachedFluids.Add(Pair.Key);
        CachedAmounts.Add(Pair.Value);
    }

 // ---- 状态行每帧刷新（含上传速度），不受行列表签名守卫影响 ---------------
    if (CurrentText)
    {
        if (!Uploader)
        {
            CurrentText->SetText(WT_LOCTEXT("FluidStatus_NoTarget", "请在云端液态上传站上打开本面板。"));
        }
        else if (CachedFluids.Num() == 0)
        {
            CurrentText->SetText(WT_LOCTEXT("FluidStatus_Empty",
                "云端暂无流体。请将上传站接入管道，流体将自动上传到这里。"));
        }
        else
        {
 // ★2026-11-22 #7：上传面板状态行同样补「云端液体：当前 X / 总 Y m³」总览（与下载站同口径）。
 // ★2026-11-22 用户拍板：状态行不再显示"全部流体总量"，只给单种上限；具体每种多少看每行。
            const float CapM3 = (World && FP_FluidCloudCapacityM3(World) > 0.f)
                ? FP_FluidCloudCapacityM3(World) : 0.f;
            const FText HintFmt = WT_LOCTEXT("FluidStatus_Hint4",
                "单种上限：{0} m³  |  上传速度：{1}");
            CurrentText->SetText(FText::Format(HintFmt,
                FP_FormatCapM3(CapM3),
                FP_FormatRateM3PerMin(Uploader->GetUploadRatePerMinute())));
        }
    }

 // 签名守卫：仅在【流体类列表】变化时重建行（数量每帧变，不进 Sig，防每帧重建乱码）。
    uint32 Sig = 0;
    for (const TSubclassOf<UFGItemDescriptor>& C : CachedFluids)
    {
        Sig = HashCombine(Sig, PointerHash(C.Get()));
    }
    if (Sig == CachedSig && FluidListBox && FluidListBox->GetChildrenCount() > 0)
    {
 // ★每 tick 原地刷数量/占比（不重建 UI）。
        FP_RefreshStatusRows(World, Uploader, CachedFluids, CachedAmounts);
        return;
    }
    CachedSig = Sig;

    if (!FluidListBox || !CurrentText)
    {
        return;
    }
    FluidListBox->ClearChildren();
    GStatusNameLabels.Reset();
    GStatusAmountLabels.Reset();
    GStatusCapLabels.Reset();
    GStatusRateLabels.Reset();
    GStatusStateLabels.Reset();
    GStatusRowActionLabels.Reset();

    if (!Uploader || CachedFluids.Num() == 0)
    {
        return;
    }

    const int32 RowCount = FMath::Min(CachedFluids.Num(), CachedAmounts.Num());
    for (int32 i = 0; i < RowCount; ++i)
    {
        const float CapM3 = (World && FP_FluidCloudCapacityM3(World) > 0.f)
            ? FP_FluidCloudCapacityM3(World) : 0.f;

 // ★2026-11-22 #215 上传状态面板行同样加小图标 + 悬停高亮（与下载面板一致）。
        UImage* RowIcon = WidgetTree->ConstructWidget<UImage>();
        {
            FSlateBrush Brush;
            Brush.SetImageSize(FVector2D(24.f, 24.f));
            if (UTexture2D* Tex = UFGItemDescriptor::GetSmallIcon(CachedFluids[i]))
            {
                Brush.SetResourceObject(Tex);
            }
            RowIcon->SetBrush(Brush);
        }

        UHorizontalBox* RowLine = WidgetTree->ConstructWidget<UHorizontalBox>();
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(RowIcon))
        {
            S->SetPadding(FMargin(8.f, 5.f, 6.f, 5.f));
            S->SetVerticalAlignment(VAlign_Center);
            S->SetHorizontalAlignment(HAlign_Left);
            S->SetSize(FSlateChildSize(ESlateSizeRule::Automatic));
        }
 // ★2026-11-22 7 列布局（上传站）：名字 / 当前 / 总容量 / 速度 / 状态（固定宽对齐）。
        const FText ColName = UFGItemDescriptor::GetItemName(CachedFluids[i]);
        const FText ColAmount = FP_FormatM3(CachedAmounts[i]);
        const FText ColCap = FP_FormatCapM3(CapM3);
        UTextBlock* NameLabel = FP_MakeCol(WidgetTree, RowLine, ColName, FP_COL_NAME, ETextJustify::Left);
        UTextBlock* AmountLabel = FP_MakeCol(WidgetTree, RowLine, ColAmount, FP_COL_AMOUNT, ETextJustify::Left);
        UTextBlock* CapLabel = FP_MakeCol(WidgetTree, RowLine, ColCap, FP_COL_CAP, ETextJustify::Left);
        UTextBlock* RateLabel = FP_MakeCol(WidgetTree, RowLine, WT_LOCTEXT("FluidCol_RateNone", "--"), FP_COL_RATE, ETextJustify::Right);
        UTextBlock* StateLabel = FP_MakeCol(WidgetTree, RowLine, WT_LOCTEXT("FluidState_IdleUp", "未上传"), FP_COL_STATE, ETextJustify::Right);
 // 弹性占位：自动撑满行内剩余宽度（清空按钮贴右）。
        UBorder* RowSpacer = WidgetTree->ConstructWidget<UBorder>();
        RowSpacer->SetPadding(FMargin(0.f));
        RowSpacer->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
        RowSpacer->SetBrushColor(FLinearColor::Transparent);
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(RowSpacer))
        {
            S->SetSize(FSlateChildSize(ESlateSizeRule::Fill));
        }

 // ★2026-11-22 行尾【清空】按钮（与固体上传站同款；液体进不了背包 ⇒ 销毁）。
        UTextBlock* ClearLabel = nullptr;
        UButton* ClearButton = FP_MakeButton(WidgetTree,
            WT_LOCTEXT("FluidBtn_Clear", "清空"), P_BTN_CLEAR, &ClearLabel);   // ★高亮：深绿
        if (ClearLabel) { ClearLabel->SetMinDesiredWidth(FP_COL_ACTION_BTN); ClearLabel->SetJustification(ETextJustify::Center); }  // ★放大+居中
        if (UButtonSlot* BtnSlot = Cast<UButtonSlot>(ClearButton->GetContentSlot()))
        {
            BtnSlot->SetPadding(FMargin(10.f, 6.f, 10.f, 6.f));
        }
        if (UHorizontalBoxSlot* S = RowLine->AddChildToHorizontalBox(ClearButton))
        {
            S->SetPadding(FMargin(4.f, 2.f, 4.f, 2.f));
            S->SetVerticalAlignment(VAlign_Center);
            S->SetSize(FSlateChildSize(ESlateSizeRule::Automatic));
        }

        UButton* RowButton = WidgetTree->ConstructWidget<UButton>();
        // ★2026-11-22 #215 高亮：Slate 样式（FButtonStyle）接管 Normal/Hovered/Pressed 纯色。
        const FButtonStyle RowStyle = FP_MakeRowButtonStyle(P_BTN, P_ROW_HOVER);
        FP_ApplyRowButtonStyle(RowButton, RowStyle);
        if (UButtonSlot* RowSlot = Cast<UButtonSlot>(RowButton->AddChild(RowLine)))
        {
            RowSlot->SetHorizontalAlignment(HAlign_Fill);
            RowSlot->SetVerticalAlignment(VAlign_Center);
            RowSlot->SetPadding(FMargin(0.f));
        }

        RowButton->TakeWidget();
 // 清空按钮闭包：销毁该行一类（与原版固体上传站的清空同口径）。
        const int32 RowIndex = i;
        ClearButton->TakeWidget();
        if (TSharedPtr<SWidget> Cached = ClearButton->GetCachedWidget())
        {
            if (TSharedPtr<SButton> SlateButton = StaticCastSharedPtr<SButton>(Cached))
            {
                SlateButton->SetOnClicked(FOnClicked::CreateLambda([this, RowIndex]() -> FReply
                {
                    // 【清空】：销毁该行一类液体，内联逻辑。
                    if (CachedFluids.IsValidIndex(RowIndex) && CachedFluids[RowIndex].Get())
                    {
                        UWorld* W = GetWorld();
                        const TSubclassOf<UFGItemDescriptor> F = CachedFluids[RowIndex];
                        const int32 Removed = FP_ClearFluidFromCloud(W, F);
                        WT_WARNF(TEXT("[fluid-status] clear '%s' removed %d item(s)."), *F->GetName(), Removed);
                        FP_RefreshStatusRows(W, GetUploader(), CachedFluids, CachedAmounts);
                        RebuildFluidList();
                    }
                    return FReply::Handled();
                }));
            }
        }

 // ★缓存行控件供每 tick 原地刷新。
        GStatusNameLabels.Add(NameLabel);
        GStatusAmountLabels.Add(AmountLabel);
        GStatusCapLabels.Add(CapLabel);
        GStatusRateLabels.Add(RateLabel);
        GStatusStateLabels.Add(StateLabel);
        GStatusRowActionLabels.Add(ClearLabel);

 // ★行间距：插入透明 spacer 把每一行隔开（用户要求"单独隔离开"）。
        UBorder* RowGap = WidgetTree->ConstructWidget<UBorder>();
        RowGap->SetPadding(FMargin(0.f, FP_ROW_GAP * 0.5f, 0.f, FP_ROW_GAP * 0.5f));
        RowGap->SetBrush(*FCoreStyle::Get().GetBrush(TEXT("WhiteBrush")));
        RowGap->SetBrushColor(FLinearColor::Transparent);
        FluidListBox->AddChild(RowGap);
        FluidListBox->AddChild(RowButton);
    }
}

void UWTFluidStatusPanelWidget::SetInputMode_Implementation()
{
 // 1.0.8AV 输入接管（同下载站选型面板，根治开面板后鼠标转视角、键盘动角色）。
    APlayerController* PC = GetOwningPlayer();
    if (!PC)
    {
        return;
    }
    FInputModeGameAndUI InputMode;
    InputMode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
    InputMode.SetHideCursorDuringCapture(false);
    if (TSharedPtr<SWidget> SlateWidget = TakeWidget())
    {
        InputMode.SetWidgetToFocus(SlateWidget.ToSharedRef());
    }
    PC->SetInputMode(InputMode);
    PC->bShowMouseCursor = true;
    PC->ResetIgnoreLookInput(); PC->SetIgnoreLookInput(true);
    PC->ResetIgnoreMoveInput(); PC->SetIgnoreMoveInput(true);
}

void UWTFluidStatusPanelWidget::OnCloseClicked()
{
 // 1.0.8AV 与下载站面板同套对称还原（摘栈 → 还原输入 → RemoveFromParent）。
    WT_FluidUnregisterInteractWidget(this, bInputRestoredBySelf);

    if (APlayerController* PC = GetOwningPlayer())
    {
        FInputModeGameOnly InputMode;
        PC->SetInputMode(InputMode);
        PC->bShowMouseCursor = false;
        PC->ResetIgnoreLookInput();
        PC->ResetIgnoreMoveInput();
    }
    bInputRestoredBySelf = true;
    RemoveFromParent();
}

void UWTFluidStatusPanelWidget::NativeDestruct()
{
 // 1.0.8AV 对称还原兜底（同下载站面板）。
    if (!bInputRestoredBySelf)
    {
        WT_FluidUnregisterInteractWidget(this, bInputRestoredBySelf);
        if (APlayerController* PC = GetOwningPlayer())
        {
            FInputModeGameOnly InputMode;
            PC->SetInputMode(InputMode);
            PC->bShowMouseCursor = false;
            PC->ResetIgnoreLookInput();
            PC->ResetIgnoreMoveInput();
        }
    }
    Super::NativeDestruct();
}