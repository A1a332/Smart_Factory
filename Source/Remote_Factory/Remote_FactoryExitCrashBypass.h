// Copyright Monsue. All Rights Reserved.
#pragma once

/**
 * 退出崩溃绕过（ABI 错位临时方案，等官方更新 SDK 后删除本文件即可）。
 *
 * 问题：本 mod 用旧 SDK(502094) 编译，游戏本体 520140。退出 GC 析构
 * AWTUpgradeStorage / AWTUpgradeCloudDownloader 的 CDO 时，本体按 520140 布局
 * 读 mCachedInputConnections（普通 TArray，非 UPROPERTY，反射拿不到），
 * 错位读到 CDO 里的指针 ⇒ FMemory::Free 收到非法块 ⇒ MallocBinned2 canary 崩。
 *
 * 绕过：在 OnEnginePreExit（早于 StaticExit/PurgeAllUObjectsOnExit）把所有
 * UObject 引用型属性清成 null、把所有数组属性清成空。对象里几乎只剩 POD，
 * 本体析构错位读到的绝大多数是 0/null，Free(nullptr) 安全，不再崩。
 *
 * 注意：只在退出瞬间跑，且 CDO 此时已无人使用 ⇒ 清零不影响任何玩法。
 * 本文件零 UObject 成员、零委托持有，自身不参与 GC。
 */
void WT_InstallExitCrashBypass();
