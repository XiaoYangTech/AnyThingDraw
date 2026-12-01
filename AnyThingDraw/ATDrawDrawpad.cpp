import AnyThingDraw.Thread.Status;

#include "ATDrawDrawpad.h"

#include "ATDrawConfiguration.h"
#include "ATDrawDisplayManagement.h"
#include "ATDrawDraw.h"
#include "ATDrawFloating.h"
#include "ATDrawHistoricalDrawpad.h"
#include "ATDrawImage.h"
#include "ATDrawMagnification.h"
#include "ATDrawPlug-in.h"
#include "ATDrawRts.h"
#include "ATDrawState.h"
#include "ATDrawText.h"
#include "ATDrawTime.h"
#include "ATDrawUpdate.h"
#include "ATDrawWindow.h"
#include "AnyThingDraw/Other/ATDrawInputs.h"

#include <queue>

#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>
#pragma comment(lib, "propsys.lib")

bool FirstDraw = true;

shared_mutex StrokeImageListSm;
vector<StrokeImageClass*> StrokeImageList;

shared_mutex StrokeBackImageSm;

bool drawWaiting; // 绘制等待：启用标识时暂时停止绘制
shared_mutex drawWaitingSm;

IMAGE drawpad; //主画板
IMAGE window_background;
bool canvasClearRequest = false;	// 画布清空请求（橡皮清空链路专用）

HHOOK DrawpadHookCall;
bool IsHotkeyDown;

// ==== 可自定义快捷键 ====
// 动作索引（0..5）：0 定格 1 穿透 2 撤销 3 结束放映 4 上一页 5 下一页
enum ShortcutActionIndex
{
	ShortcutActionFreeze = 0,
	ShortcutActionPenetrate = 1,
	ShortcutActionRecall = 2,
	ShortcutActionEndShow = 3,
	ShortcutActionPreviousPage = 4,
	ShortcutActionNextPage = 5,
	ShortcutActionToggleMode = 6,
};

// 快捷键捕获：设置界面把 shortcutCaptureAction 置为动作索引后，钩子开始接管按键；
// 捕获到主键或按 ESC 取消后写回 vk/mods，由设置界面读取结果后把 action 复位为 -1
ATDrawAtomic<int> shortcutCaptureAction = -1;
ATDrawAtomic<unsigned> shortcutCaptureVk = 0;      // 0xFFFFFFFF 表示取消
ATDrawAtomic<unsigned> shortcutCaptureMods = 0;    // bit0 ctrl bit1 shift bit2 alt bit3 win
ATDrawAtomic<unsigned> shortcutCaptureSession = 0;

// 修饰键状态统一走钩子维护的按键表（不依赖 ExMessage.prevdown）
static bool ShortcutCtrlDown()
{
	return ATDrawInputs::IsKeyBoardDown(VK_CONTROL) || ATDrawInputs::IsKeyBoardDown(VK_LCONTROL) || ATDrawInputs::IsKeyBoardDown(VK_RCONTROL);
}
static bool ShortcutShiftDown()
{
	return ATDrawInputs::IsKeyBoardDown(VK_SHIFT) || ATDrawInputs::IsKeyBoardDown(VK_LSHIFT) || ATDrawInputs::IsKeyBoardDown(VK_RSHIFT);
}
static bool ShortcutAltDown()
{
	return ATDrawInputs::IsKeyBoardDown(VK_MENU) || ATDrawInputs::IsKeyBoardDown(VK_LMENU) || ATDrawInputs::IsKeyBoardDown(VK_RMENU);
}
static bool ShortcutWinDown()
{
	return ATDrawInputs::IsKeyBoardDown(VK_LWIN) || ATDrawInputs::IsKeyBoardDown(VK_RWIN);
}

using ShortcutBinding = decltype(setlist.shortcut.freeze);

static ShortcutBinding* ShortcutBindingOf(int action)
{
	switch (action)
	{
	case ShortcutActionFreeze: return &setlist.shortcut.freeze;
	case ShortcutActionPenetrate: return &setlist.shortcut.penetrate;
	case ShortcutActionToggleMode: return &setlist.shortcut.toggleMode;
	case ShortcutActionRecall: return &setlist.shortcut.recall;
	case ShortcutActionEndShow: return &setlist.shortcut.endShow;
	case ShortcutActionPreviousPage: return &setlist.shortcut.previousPage;
	case ShortcutActionNextPage: return &setlist.shortcut.nextPage;
	default: return nullptr;
	}
}

// 命中指定动作的第 slot 个键槽（修饰键必须与当前状态完全一致）
static bool ShortcutSlotMatch(int action, int slot, UINT vk)
{
	if (slot < 0 || slot >= 3 || vk == 0) return false;

	ShortcutBinding* binding = ShortcutBindingOf(action);
	if (binding == nullptr) return false;

	const int boundVk = binding->vk[slot].load();
	if (boundVk == 0 || static_cast<UINT>(boundVk) != vk) return false;

	return binding->ctrl[slot].load() == ShortcutCtrlDown()
		&& binding->shift[slot].load() == ShortcutShiftDown()
		&& binding->alt[slot].load() == ShortcutAltDown()
		&& binding->win[slot].load() == ShortcutWinDown();
}

// 命中该动作任意一个键槽
static bool ShortcutAnyMatch(int action, UINT vk)
{
	return ShortcutSlotMatch(action, 0, vk)
		|| ShortcutSlotMatch(action, 1, vk)
		|| ShortcutSlotMatch(action, 2, vk);
}

// 固定快捷键（撤销 / 结束放映 / 上一页 / 下一页），不再允许修改
static bool FixedShortcutMatch(int action, UINT vk)
{
	const bool ctrl = ShortcutCtrlDown();
	const bool shift = ShortcutShiftDown();
	const bool alt = ShortcutAltDown();
	const bool win = ShortcutWinDown();
	const bool plain = !ctrl && !shift && !alt && !win;

	switch (action)
	{
	case ShortcutActionRecall: return vk == 'Z' && ctrl && !shift && !alt && !win;
	case ShortcutActionEndShow: return vk == VK_ESCAPE && plain;
	case ShortcutActionPreviousPage: return plain && (vk == VK_PRIOR || vk == VK_LEFT || vk == VK_UP || vk == VK_BACK);
	case ShortcutActionNextPage: return plain && (vk == VK_NEXT || vk == VK_SPACE || vk == VK_RIGHT || vk == VK_DOWN || vk == VK_RETURN);
	default: return false;
	}
}

// 切换选择/批注：支持纯修饰键组合（vk=0）或普通键+修饰键
static bool ToggleShortcutPressed(UINT vk, bool keyDownEvent)
{
	ShortcutBinding& binding = setlist.shortcut.toggleMode;
	const bool ctrl = ShortcutCtrlDown();
	const bool shift = ShortcutShiftDown();
	const bool alt = ShortcutAltDown();
	const bool win = ShortcutWinDown();
	const bool modsMatch = (ctrl == binding.ctrl[0].load()) && (shift == binding.shift[0].load())
		&& (alt == binding.alt[0].load()) && (win == binding.win[0].load());

	const int mainVk = binding.vk[0].load();
	if (mainVk == 0)
	{
		return modsMatch && (ctrl || shift || alt || win);
	}
	return modsMatch && keyDownEvent && static_cast<UINT>(mainVk) == vk;
}

LRESULT CALLBACK DrawpadHookCallback(int nCode, WPARAM wParam, LPARAM lParam)
{
	if (nCode >= 0 && (wParam == WM_KEYDOWN || wParam == WM_KEYUP || wParam == WM_SYSKEYDOWN || wParam == WM_SYSKEYUP))
	{
		KBDLLHOOKSTRUCT* pKeyInfo = (KBDLLHOOKSTRUCT*)lParam;

		// 快捷键捕获模式：只在尚未取得结果（vk==0）时接管按键；
		// 取得结果后立即恢复正常按键处理，设置界面下一帧读取结果并复位 action/vk，
		// 这样设置界面异常关闭时也不会让全局键盘一直被吞
		static chrono::steady_clock::time_point shortcutCaptureStartHook;
		static bool shortcutCaptureHookActive = false;
		static unsigned shortcutCaptureLastSession = 0;
		const unsigned shortcutCaptureCurrentSession = shortcutCaptureSession.load();
		if (shortcutCaptureCurrentSession != shortcutCaptureLastSession)
		{
			shortcutCaptureLastSession = shortcutCaptureCurrentSession;
			shortcutCaptureHookActive = false;
		}
		if (shortcutCaptureAction.load() >= 0 && shortcutCaptureVk.load() == 0)
		{
			if (!shortcutCaptureHookActive)
			{
				shortcutCaptureHookActive = true;
				shortcutCaptureStartHook = chrono::steady_clock::now();
			}
			else if (chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - shortcutCaptureStartHook).count() > 15)
			{
				// 超时仍未捕获到按键：自动退出捕获模式
				shortcutCaptureAction = -1;
				shortcutCaptureHookActive = false;
			}
		}
		else if (shortcutCaptureAction.load() < 0) shortcutCaptureHookActive = false;

		if (shortcutCaptureAction.load() >= 0 && shortcutCaptureVk.load() == 0)
		{
			const bool isKeyDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
			const BYTE captureVk = (BYTE)pKeyInfo->vkCode;

			// 同步按键状态表，保证捕获时读到的修饰键状态准确
			ATDrawInputs::SetKeyBoardDown(captureVk, isKeyDown);

			// 切换选择/批注：支持"只按修饰键组合"（默认 Ctrl+Win+Alt）
			static bool toggleCaptureActive = false;
			static unsigned toggleCaptureModsHeld = 0;
			static unsigned toggleCaptureSession = 0;
			if (shortcutCaptureSession.load() != toggleCaptureSession)
			{
				toggleCaptureSession = shortcutCaptureSession.load();
				toggleCaptureActive = false;
				toggleCaptureModsHeld = 0;
			}
			if (shortcutCaptureAction.load() == ShortcutActionToggleMode)
			{
				if (!toggleCaptureActive)
				{
					toggleCaptureActive = true;
					toggleCaptureModsHeld = 0;
				}

				auto currentMods = []()
				{
					unsigned m = 0;
					if (ShortcutCtrlDown()) m |= 0x1;
					if (ShortcutShiftDown()) m |= 0x2;
					if (ShortcutAltDown()) m |= 0x4;
					if (ShortcutWinDown()) m |= 0x8;
					return m;
				};
				const bool isModifierKey = (captureVk == VK_CONTROL || captureVk == VK_LCONTROL || captureVk == VK_RCONTROL ||
					captureVk == VK_SHIFT || captureVk == VK_LSHIFT || captureVk == VK_RSHIFT ||
					captureVk == VK_MENU || captureVk == VK_LMENU || captureVk == VK_RMENU ||
					captureVk == VK_LWIN || captureVk == VK_RWIN);

				if (isKeyDown)
				{
					if (captureVk == VK_ESCAPE)
					{
						shortcutCaptureVk = 0xFFFFFFFFu;
						toggleCaptureActive = false;
						shortcutCaptureHookActive = false;
						return 1;
					}
					if (isModifierKey)
					{
						toggleCaptureModsHeld |= currentMods();
					}
					else
					{
						shortcutCaptureVk = static_cast<unsigned>(captureVk);
						shortcutCaptureMods = currentMods();
						toggleCaptureActive = false;
						shortcutCaptureHookActive = false;
					}
				}
				else if (currentMods() == 0)
				{
					if (toggleCaptureModsHeld != 0)
					{
						// 0xFFFFFFFE：纯修饰键组合，mods 为组合内容
						shortcutCaptureVk = 0xFFFFFFFEu;
						shortcutCaptureMods = toggleCaptureModsHeld;
						shortcutCaptureHookActive = false;
					}
					toggleCaptureActive = false;
				}
				return 1;
			}
			toggleCaptureActive = false;

			if (isKeyDown)
			{
				// 单独按下修饰键：忽略并继续等待主键
				if (captureVk == VK_CONTROL || captureVk == VK_LCONTROL || captureVk == VK_RCONTROL ||
					captureVk == VK_SHIFT || captureVk == VK_LSHIFT || captureVk == VK_RSHIFT ||
					captureVk == VK_MENU || captureVk == VK_LMENU || captureVk == VK_RMENU ||
					captureVk == VK_LWIN || captureVk == VK_RWIN)
				{
					return 1;
				}

				// ESC 取消捕获
				if (captureVk == VK_ESCAPE)
				{
					shortcutCaptureVk = 0xFFFFFFFFu;
					shortcutCaptureHookActive = false;
					return 1;
				}

				unsigned mods = 0;
				if (ShortcutCtrlDown()) mods |= 0x1;
				if (ShortcutShiftDown()) mods |= 0x2;
				if (ShortcutAltDown()) mods |= 0x4;
				if (ShortcutWinDown()) mods |= 0x8;

				shortcutCaptureVk = static_cast<unsigned>(captureVk);
				shortcutCaptureMods = mods;
				shortcutCaptureHookActive = false;
			}

			return 1;
		}

		if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) ATDrawInputs::SetKeyBoardDown((BYTE)pKeyInfo->vkCode, true);
		else if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) ATDrawInputs::SetKeyBoardDown((BYTE)pKeyInfo->vkCode, false);

		// 切换选择/批注（默认 Ctrl + Win + Alt，可自定义）
		const bool keyDownEvent = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
		const bool togglePressed = ToggleShortcutPressed(pKeyInfo->vkCode, keyDownEvent);
		if (!IsHotkeyDown && togglePressed)
		{
			IsHotkeyDown = true;

			if (stateMode.StateModeSelect == StateModeSelectEnum::ATDrawSelection) ChangeStateModeToPen();
			else ChangeStateModeToSelection();
		}
		else if (IsHotkeyDown && !togglePressed) IsHotkeyDown = false;

		// 全局状态变量
		bool checkEndShowIsChecking = CheckEndShow.isChecking;

		// PPT模式：按键反馈
		if (PptInfoState.TotalPage != -1 && !checkEndShowIsChecking)
		{
			// 检查按下的键（使用可自定义的上一页/下一页快捷键）
			if (ATDrawInputs::IsKeyBoardDown((BYTE)pKeyInfo->vkCode))
			{
				if (FixedShortcutMatch(ShortcutActionNextPage, pKeyInfo->vkCode))
				{
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::BottomSide_LeftPageWidget_NextPage].FillColor.v = RGBA(200, 200, 200, 255);
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::BottomSide_RightPageWidget_NextPage].FillColor.v = RGBA(200, 200, 200, 255);
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::MiddleSide_LeftPageWidget_NextPage].FillColor.v = RGBA(200, 200, 200, 255);
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::MiddleSide_RightPageWidget_NextPage].FillColor.v = RGBA(200, 200, 200, 255);
				}
				else if (FixedShortcutMatch(ShortcutActionPreviousPage, pKeyInfo->vkCode))
				{
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::BottomSide_LeftPageWidget_PreviousPage].FillColor.v = RGBA(200, 200, 200, 255);
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::BottomSide_RightPageWidget_PreviousPage].FillColor.v = RGBA(200, 200, 200, 255);
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::MiddleSide_LeftPageWidget_PreviousPage].FillColor.v = RGBA(200, 200, 200, 255);
					pptUiRoundRectWidget[PptUiRoundRectWidgetID::MiddleSide_RightPageWidget_PreviousPage].FillColor.v = RGBA(200, 200, 200, 255);
				}
				// 结束放映键无需按键高亮
			}
		}
		// 传递拦截（主要是快捷键）
		if (stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection && !penetrate.select)
		{
			ExMessage msgKey = {};
			msgKey.message = wParam;
			msgKey.vkcode = (BYTE)pKeyInfo->vkCode;

			// 借用结构：是否按下 ctrl
			msgKey.prevdown = ShortcutCtrlDown();

			int index = hiex::GetWindowIndex(drawpad_window, false);
			unique_lock lg_vecWindows_vecMessage_sm(hiex::g_vecWindows_vecMessage_sm[index]);
			hiex::g_vecWindows[index].vecMessage.push_back(msgKey);
			lg_vecWindows_vecMessage_sm.unlock();

			// PPT 模式下，仅拦截可自定义的翻页/结束放映快捷键并转译，支持长按翻页
			// 注意：不再整段吞掉 A-Z / 0-9（保留说明），其余按键交给系统处理
			if (PptInfoState.TotalPage != -1 && !checkEndShowIsChecking &&
				(FixedShortcutMatch(ShortcutActionPreviousPage, pKeyInfo->vkCode) ||
				FixedShortcutMatch(ShortcutActionNextPage, pKeyInfo->vkCode) ||
				FixedShortcutMatch(ShortcutActionEndShow, pKeyInfo->vkCode)))
			{
				return 1;
			}

			// 命中自定义的定格/穿透/撤销键时同样吞掉，避免同时传给底层软件（如 PPT）
			if (ShortcutAnyMatch(ShortcutActionFreeze, pKeyInfo->vkCode) ||
				ShortcutAnyMatch(ShortcutActionPenetrate, pKeyInfo->vkCode))
			{
				return 1;
			}
		}

		// 定格所需的额外情况（禁用，否则用户会无法使用 Ctrl + Q 快捷键：后续提供选项，让可以全局指定）
		/*
		else if (stateMode.StateModeSelect == StateModeSelectEnum::ATDrawSelection && (KeyBoradDown[VK_CONTROL] || KeyBoradDown[VK_LCONTROL] || KeyBoradDown[VK_RCONTROL]) && (BYTE)pKeyInfo->vkCode == (BYTE)0x51)
		{
			ExMessage msgKey = {};
			msgKey.message = wParam;
			msgKey.vkcode = (BYTE)0x51;
			msgKey.prevdown = true; // 借用结构：按下 ctrl

			int index = hiex::GetWindowIndex(drawpad_window, false);
			unique_lock lg_vecWindows_vecMessage_sm(hiex::g_vecWindows_vecMessage_sm[index]);
			hiex::g_vecWindows[index].vecMessage.push_back(msgKey);
			lg_vecWindows_vecMessage_sm.unlock();

			return 1;
		}
		*/
		// 穿透所需的额外情况（穿透模式下禁用 Ctrl + E，用于关闭穿透）
		else if (penetrate.select && ShortcutAnyMatch(ShortcutActionPenetrate, pKeyInfo->vkCode))
		{
			ExMessage msgKey = {};
			msgKey.message = wParam;
			msgKey.vkcode = (BYTE)pKeyInfo->vkCode;
			msgKey.prevdown = ShortcutCtrlDown(); // 借用结构：按下 ctrl

			int index = hiex::GetWindowIndex(drawpad_window, false);
			unique_lock lg_vecWindows_vecMessage_sm(hiex::g_vecWindows_vecMessage_sm[index]);
			hiex::g_vecWindows[index].vecMessage.push_back(msgKey);
			lg_vecWindows_vecMessage_sm.unlock();

			return 1;
		}
	}

	// 继续传递事件给下一个钩子或目标窗口
	return CallNextHookEx(DrawpadHookCall, nCode, wParam, lParam);
}
void DrawpadInstallHook()
{
	// 安装钩子
	DrawpadHookCall = SetWindowsHookEx(WH_KEYBOARD_LL, DrawpadHookCallback, NULL, 0);
	if (DrawpadHookCall == NULL) return;

	MSG msg;
	while (!offSignal && GetMessage(&msg, NULL, 0, 0))
	{
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}

	// 卸载钩子
	UnhookWindowsHookEx(DrawpadHookCall);
}
void KeyboardInteraction()
{
	ExMessage m;
	while (!offSignal)
	{
		hiex::getmessage_win32(&m, EM_KEY, drawpad_window);

		// 键盘按下：WM_KEYDOWN / WM_SYSKEYDOWN（Alt 组合键）
		const bool isKeyDownMessage = (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN);

		if (PptInfoState.TotalPage != -1)
		{
			if (isKeyDownMessage && (FixedShortcutMatch(ShortcutActionPreviousPage, m.vkcode) || FixedShortcutMatch(ShortcutActionNextPage, m.vkcode)))
			{
				auto vkcode = m.vkcode;

				if (FixedShortcutMatch(ShortcutActionPreviousPage, vkcode))
				{
					// 上一页
					FocusPptShow();

					PreviousPptSlides();

					std::chrono::high_resolution_clock::time_point KeyboardInteractionManipulated = std::chrono::high_resolution_clock::now();
					while (1)
					{
						if (!ATDrawInputs::IsKeyBoardDown(vkcode)) break;

						if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - KeyboardInteractionManipulated).count() >= 400) PreviousPptSlides();

						this_thread::sleep_for(chrono::milliseconds(15));
					}
				}
				else
				{
					// 下一页
					int temp_currentpage = PptInfoState.CurrentPage;
					if (temp_currentpage == -1 && stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection && penetrate.select == false)
					{
						if (CheckEndShow.Check())
						{
							ChangeStateModeToSelection();
							EndPptShow();
						}
					}
					else if (temp_currentpage == -1)
					{
						EndPptShow();
					}
					else
					{
						FocusPptShow();

						NextPptSlides(temp_currentpage);

						std::chrono::high_resolution_clock::time_point KeyboardInteractionManipulated = std::chrono::high_resolution_clock::now();
						while (1)
						{
							if (!ATDrawInputs::IsKeyBoardDown(vkcode)) break;

							if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - KeyboardInteractionManipulated).count() >= 400)
							{
								temp_currentpage = PptInfoState.CurrentPage;
								if (temp_currentpage == -1 && stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection && penetrate.select == false)
								{
									if (CheckEndShow.Check())
									{
										ChangeStateModeToSelection();
										EndPptShow();
									}
									break;
								}
								else if (temp_currentpage == -1) break;

								NextPptSlides(temp_currentpage);
							}

							this_thread::sleep_for(chrono::milliseconds(15));
						}
					}
				}
			}
			else if (isKeyDownMessage && FixedShortcutMatch(ShortcutActionEndShow, m.vkcode))
			{
				auto vkcode = m.vkcode;

				while (ATDrawInputs::IsKeyBoardDown(vkcode)) this_thread::sleep_for(chrono::milliseconds(20));

				if (stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection && penetrate.select == false)
				{
					if (CheckEndShow.Check())
					{
						ChangeStateModeToSelection();
						EndPptShow();
					}
				}
				else EndPptShow();
			}
		}

		// 定格 Ctrl + Q
		if (isKeyDownMessage && ShortcutAnyMatch(ShortcutActionFreeze, m.vkcode))
		{
			while (1)
			{
				if (!ATDrawInputs::IsKeyBoardDown((BYTE)m.vkcode))
				{
					if (FreezeFrame.mode != 1)
					{
						FreezeFrame.mode = 1;
						penetrate.select = false;

						if (stateMode.StateModeSelect == StateModeSelectEnum::ATDrawSelection) FreezeFrame.select = true;
					}
					else
					{
						FreezeFrame.mode = 0;
						FreezeFrame.select = false;
					}

					break;
				}

				this_thread::sleep_for(chrono::milliseconds(10));
			}
		}
		// 穿透 Ctrl + E
		if (isKeyDownMessage && ShortcutAnyMatch(ShortcutActionPenetrate, m.vkcode))
		{
			while (1)
			{
				if (!ATDrawInputs::IsKeyBoardDown((BYTE)m.vkcode))
				{
					if (stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection)
					{
						if (penetrate.select)
						{
							penetrate.select = false;
							if (FreezeFrame.mode == 2) FreezeFrame.mode = 1;
						}
						else
						{
							if (FreezeFrame.mode == 1) FreezeFrame.mode = 2;
							penetrate.select = true;
						}
					}

					break;
				}

				this_thread::sleep_for(chrono::milliseconds(10));
			}
		}

		// 撤回 Ctrl + Z
		if (isKeyDownMessage && FixedShortcutMatch(ShortcutActionRecall, m.vkcode))
		{
			while (1)
			{
				if (!ATDrawInputs::IsKeyBoardDown((BYTE)m.vkcode))
				{
					if (stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection && (!RecallImage.empty() || (!FirstDraw && RecallImagePeak == 0))) ATDrawRecall();

					break;
				}

				this_thread::sleep_for(chrono::milliseconds(10));
			}
		}

		hiex::flushmessage_win32(EM_KEY, drawpad_window);
	}
}

LRESULT CALLBACK DrawpadMsgCallback(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		// 禁用系统手势
	case WM_TABLET_QUERYSYSTEMGESTURESTATUS:
	{
		DWORD flags = 0;
		flags |= (0x00000001);
		flags |= (0x00000008);
		flags |= (0x00000100);
		flags |= (0x00000200);
		flags |= (0x00010000);
		return (LRESULT)flags;
	}

	// 隐藏触控指针
	case WM_SETCURSOR:
	{
		if (LOWORD(lParam) == HTCLIENT)
		{
			if (setlist.hideTouchPointer)
			{
				if (touchNum)
				{
					SetCursor(NULL);
					return TRUE;
				}
			}
		}
		break;
	}

	// 兼容鼠标消息
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
	case WM_MOUSEMOVE:
	case WM_LBUTTONUP:
	case WM_RBUTTONUP:
	{
		if (useMouseInput)
		{
			HandleMouseInput(hWnd, msg, wParam, lParam);
			break;
		}
	}

	default:
		return HIWINDOW_DEFAULT_PROC;
	}

	return HIWINDOW_DEFAULT_PROC;
}

// 落笔预备
shared_mutex prepareCanvasQueueSm;
queue<IMAGE*> prepareCanvasQueue;
void PrepareCanvas(int width, int height)
{
	for (;;)
	{
		shared_lock<shared_mutex> lockPrepareCanvasQueue1(prepareCanvasQueueSm);
		int queueSize = prepareCanvasQueue.size();
		lockPrepareCanvasQueue1.unlock();
		if (queueSize >= setlist.performanceSetting.preparationQuantity) break;

		IMAGE* canvas = new IMAGE(width, height);
		SetImageColor(*canvas, RGBA(0, 0, 0, 0), true);

		unique_lock<shared_mutex> lockPrepareCanvasQueue2(prepareCanvasQueueSm);
		prepareCanvasQueue.push(canvas);
		lockPrepareCanvasQueue2.unlock();
	}
}
void ResetPrepareCanvas()
{
	int width = MainMonitor.MonitorWidth;
	int height = MainMonitor.MonitorHeight;

	unique_lock<shared_mutex> lockPrepareCanvasQueue1(prepareCanvasQueueSm);
	while (prepareCanvasQueue.size() != setlist.performanceSetting.preparationQuantity)
	{
		if (prepareCanvasQueue.size() > setlist.performanceSetting.preparationQuantity)
		{
			delete prepareCanvasQueue.front();
			prepareCanvasQueue.pop();
		}
		else
		{
			IMAGE* canvas = new IMAGE(width, height);
			SetImageColor(*canvas, RGBA(0, 0, 0, 0), true);

			prepareCanvasQueue.push(canvas);
		}
	}
	lockPrepareCanvasQueue1.unlock();
}

void MultiFingerDrawing(LONG pid, TouchMode initialMode, StateModeClass stateInfo, StateModeSelectEnum stateModeSelect)
{
	struct
	{
		int width;
		int height;
	} screenInfo;
	{
		screenInfo.width = MainMonitor.MonitorWidth;
		screenInfo.height = MainMonitor.MonitorHeight;
	}

	struct
	{
		int x, y;
		int previousX, previousY;
	} pointInfo;
	{
		pointInfo.x = 0;
		pointInfo.y = 0;
		pointInfo.previousX = initialMode.pt.x;
		pointInfo.previousY = initialMode.pt.y;
	}

	IMAGE* Canvas = nullptr;
	{
		unique_lock<shared_mutex> lockPrepareCanvasQueue1(prepareCanvasQueueSm);
		if (!prepareCanvasQueue.empty())
		{
			Canvas = prepareCanvasQueue.front();
			prepareCanvasQueue.pop();
			lockPrepareCanvasQueue1.unlock();

			if (Canvas->getwidth() != screenInfo.width || Canvas->getheight() != screenInfo.height)
			{
				Canvas->Resize(screenInfo.width, screenInfo.height);
				SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
			}
		}
		else
		{
			lockPrepareCanvasQueue1.unlock();

			Canvas = new IMAGE(screenInfo.width, screenInfo.height);
			SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
		}
		thread(PrepareCanvas, screenInfo.width, screenInfo.height).detach();
		if (Canvas == nullptr) return;
	}

	// 绘制画布定义
	TouchMode mode;
	Graphics graphics(GetImageHDC(Canvas));
	graphics.SetSmoothingMode(SmoothingModeHighQuality);

	// 绘制队列
	StrokeImageClass* multiStrokeImage = new StrokeImageClass;
	multiStrokeImage->canvas = Canvas;

	if (stateModeSelect == StateModeSelectEnum::ATDrawPen)
	{
		double accurateWritingDistance = 0;
		int instantWritingDistance = 0;
		RECT inkTangentRectangle = { -1,-1,-1,-1 };

		vector<Point> actualPoints = { Point(pointInfo.previousX, pointInfo.previousY) }; // 实际点集

		//首次绘制（后续修改，即画点）
		{
			if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenBrush1)
			{
				hiex::EasyX_Gdiplus_SolidEllipse(float((float)pointInfo.previousX - stateInfo.Pen.Brush1.width / 2.0), float((float)pointInfo.previousY - stateInfo.Pen.Brush1.width / 2.0), stateInfo.Pen.Brush1.width, stateInfo.Pen.Brush1.width, stateInfo.Pen.Brush1.color, false, SmoothingModeHighQuality, Canvas);
			}
			else if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenHighlighter1)
			{
				hiex::EasyX_Gdiplus_SolidEllipse(float((float)pointInfo.previousX - stateInfo.Pen.Highlighter1.width / 2.0), float((float)pointInfo.previousY - stateInfo.Pen.Highlighter1.width / 2.0), stateInfo.Pen.Highlighter1.width, stateInfo.Pen.Highlighter1.width, stateInfo.Pen.Highlighter1.color, false, SmoothingModeHighQuality, Canvas);
			}
		}

		// 进入绘制刷新队列
		{
			if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenHighlighter1) multiStrokeImage->alpha = 130;
			else multiStrokeImage->alpha = 255;

			unique_lock lockStrokeImageListSm(StrokeImageListSm);
			StrokeImageList.emplace_back(multiStrokeImage);
			lockStrokeImageListSm.unlock();
		}

		// 待修改
		POINT StopTimingPoint = { -1,-1 };
		bool StopTimingDisable = !setlist.waitStraighten;
		chrono::high_resolution_clock::time_point StopTiming = std::chrono::high_resolution_clock::now();
		while (1)
		{
			// 确认触摸点存在
			{
				shared_lock<shared_mutex> lockPointPosSm(touchPosSm);
				{
					if (TouchPos.find(pid) == TouchPos.end())
					{
						lockPointPosSm.unlock();
						break;
					}
					mode = TouchPos[pid];
				}
				lockPointPosSm.unlock();

				shared_lock lockPointListSm(pointListSm);
				auto it = std::find(TouchList.begin(), TouchList.end(), pid);
				lockPointListSm.unlock();
				if (it == TouchList.end()) break;
			}

			// 停留拉直
			if (!StopTimingDisable && stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenBrush1 && !actualPoints.empty())
			{
				if (sqrt((mode.pt.x - StopTimingPoint.x) * (mode.pt.x - StopTimingPoint.x) + (mode.pt.y - StopTimingPoint.y) * (mode.pt.y - StopTimingPoint.y)) > stopTimingError)
				{
					StopTimingPoint = mode.pt;
					StopTiming = chrono::high_resolution_clock::now();
				}
				else if (chrono::duration_cast<chrono::milliseconds>(chrono::high_resolution_clock::now() - StopTiming).count() >= 600)
				{
					double distance = EuclideanDistanceP(actualPoints.front(), actualPoints.back());

					double redundance = max(15.0 * drawingScale, (distance / drawingScale * 0.03409 + 10.9092) * drawingScale) * 2.0f; // 降低精度
					if (distance / drawingScale >= 120 && (abs(inkTangentRectangle.left - inkTangentRectangle.right) / drawingScale >= 120 || abs(inkTangentRectangle.top - inkTangentRectangle.bottom) / drawingScale >= 120) && isLine(actualPoints, redundance, drawingScale, std::chrono::high_resolution_clock::now()))
					{
						stateInfo.StateModeSelect = StateModeSelectEnum::ATDrawShape;
						stateInfo.Shape.ModeSelect = ShapeModeSelectEnum::ATDrawShapeStraightLine1;
						stateInfo.Shape.StraightLine1.width = stateInfo.Pen.Brush1.width;
						stateInfo.Shape.StraightLine1.color = stateInfo.Pen.Brush1.color;
						pointInfo.previousX = actualPoints[0].X, pointInfo.previousY = actualPoints[0].Y;

						goto DelayStraighteningTarget;
					}
					else StopTimingDisable = true;
				}
			}

			// 过滤未动触摸点
			{
				if (mode.pt.x == pointInfo.previousX && mode.pt.y == pointInfo.previousY)
				{
					//chrono::high_resolution_clock::time_point reckon;
					//reckon = chrono::high_resolution_clock::now();

					if (!setlist.performanceSetting.superDraw)
					{
						this_thread::sleep_for(chrono::milliseconds(1));
					}

					//double tmp = chrono::duration<double, std::milli>(chrono::high_resolution_clock::now() - reckon).count();
					//cerr << tmp << "ms" << endl;

					continue;
				}
			}

			// 绘制
			{
				Pen pen(hiex::ConvertToGdiplusColor(RGBA(0, 0, 0, 255), false));
				pen.SetEndCap(LineCapRound);
				if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenBrush1)
				{
					pen.SetColor(hiex::ConvertToGdiplusColor(stateInfo.Pen.Brush1.color, false));
					pen.SetWidth(stateInfo.Pen.Brush1.width);
				}
				else if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenHighlighter1)
				{
					pen.SetColor(hiex::ConvertToGdiplusColor(stateInfo.Pen.Highlighter1.color, false));
					pen.SetWidth(stateInfo.Pen.Highlighter1.width);
				}

				// 绘制
				//unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
				graphics.DrawLine(&pen, pointInfo.previousX, pointInfo.previousY, (pointInfo.x = mode.pt.x), (pointInfo.y = mode.pt.y));
				//lockMultiStrokeImage.unlock();

				// 绘制计算
				{
					accurateWritingDistance += EuclideanDistance({ pointInfo.previousX, pointInfo.previousY }, { mode.pt.x, mode.pt.y });

					if (pointInfo.x < inkTangentRectangle.left || inkTangentRectangle.left == -1) inkTangentRectangle.left = pointInfo.x;
					if (pointInfo.y < inkTangentRectangle.top || inkTangentRectangle.top == -1) inkTangentRectangle.top = pointInfo.y;
					if (pointInfo.x > inkTangentRectangle.right || inkTangentRectangle.right == -1) inkTangentRectangle.right = pointInfo.x;
					if (pointInfo.y > inkTangentRectangle.bottom || inkTangentRectangle.bottom == -1) inkTangentRectangle.bottom = pointInfo.y;

					instantWritingDistance += (int)EuclideanDistance({ pointInfo.previousX, pointInfo.previousY }, { mode.pt.x, mode.pt.y });
					if (instantWritingDistance >= 4)
					{
						actualPoints.push_back(Point(pointInfo.x, pointInfo.y));
						instantWritingDistance %= 4;
					}

					pointInfo.previousX = pointInfo.x, pointInfo.previousY = pointInfo.y;
				}
			}
		}

		//智能绘图模块
		{
			if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenBrush1)
			{
				//直线绘制
				double distance = EuclideanDistanceP(actualPoints.front(), actualPoints.back());

				double redundance = max(15.0 * drawingScale, (distance / drawingScale * 0.03409 + 10.9092) * drawingScale);
				if (setlist.liftStraighten && distance / drawingScale >= 120 && (abs(inkTangentRectangle.left - inkTangentRectangle.right) / drawingScale >= 120 || abs(inkTangentRectangle.top - inkTangentRectangle.bottom) / drawingScale >= 120) && isLine(actualPoints, redundance, drawingScale, std::chrono::high_resolution_clock::now()))
				{
					Point start(actualPoints[0]), end(actualPoints[actualPoints.size() - 1]);

					// 智能绘图：端点匹配
					if (setlist.pointAdsorption)
					{
						//起点匹配
						{
							Point start_target = start;
							double distance = 10 * drawingScale;

							std::shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { start.X,start.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { start.X,start.Y });
										start_target = { point.first,point.second };
									}
								}
							}
							LockExtremePointSm.unlock();

							start = start_target;
						}
						//终点匹配
						{
							Point end_target = end;
							double distance = 10 * drawingScale;

							std::shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { end.X,end.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { end.X,end.Y });
										end_target = { point.first,point.second };
									}
								}
							}
							LockExtremePointSm.unlock();

							end = end_target;
						}
					}

					std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
					extreme_point[{start.X, start.Y}] = extreme_point[{end.X, end.Y}] = true;
					LockExtremePointSm.unlock();

					Pen pen(hiex::ConvertToGdiplusColor(RGBA(0, 0, 0, 255), false));
					pen.SetStartCap(LineCapRound);
					pen.SetEndCap(LineCapRound);

					pen.SetColor(hiex::ConvertToGdiplusColor(stateInfo.Pen.Brush1.color, false));
					pen.SetWidth(stateInfo.Pen.Brush1.width);

					unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
					SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
					graphics.DrawLine(&pen, start.X, start.Y, end.X, end.Y);
					lockMultiStrokeImage.unlock();
				}

				//平滑曲线
				else if (setlist.smoothWriting && actualPoints.size() > 2)
				{
					Pen pen(hiex::ConvertToGdiplusColor(RGBA(0, 0, 0, 255), false));
					pen.SetLineJoin(LineJoinRound);
					pen.SetStartCap(LineCapRound);
					pen.SetEndCap(LineCapRound);

					pen.SetColor(hiex::ConvertToGdiplusColor(stateInfo.Pen.Brush1.color, false));
					pen.SetWidth(stateInfo.Pen.Brush1.width);

					unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
					SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
					graphics.DrawCurve(&pen, actualPoints.data(), actualPoints.size(), 0.4f);
					lockMultiStrokeImage.unlock();
				}
			}
			else if (stateInfo.Pen.ModeSelect == PenModeSelectEnum::ATDrawPenHighlighter1)
			{
				//平滑曲线
				if (setlist.smoothWriting && actualPoints.size() > 2)
				{
					Pen pen(hiex::ConvertToGdiplusColor(RGBA(0, 0, 0, 255), false));
					pen.SetLineJoin(LineJoinRound);
					pen.SetStartCap(LineCapRound);
					pen.SetEndCap(LineCapRound);

					pen.SetColor(hiex::ConvertToGdiplusColor(stateInfo.Pen.Highlighter1.color, false));
					pen.SetWidth(stateInfo.Pen.Highlighter1.width);

					unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
					SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
					graphics.DrawCurve(&pen, actualPoints.data(), actualPoints.size(), 0.4f);
					lockMultiStrokeImage.unlock();
				}
			}
		}
	}
	else if (stateModeSelect == StateModeSelectEnum::ATDrawEraser)
	{
		double speed;
		double rubbersize, trubbersize = -1;
		int eraserMode = 2;

		// 设定画布
		shared_lock lockStrokeBackImageSm(StrokeBackImageSm);
		Graphics eraser(GetImageHDC(&drawpad));
		lockStrokeBackImageSm.unlock();

		// 初始智能橡皮粗细
		{
			if (setlist.eraserSetting.eraserMode <= 0 && (initialMode.pressure != 0.0 && !initialMode.isInvertedCursor)) eraserMode = 0; // 压感粗细
			else if (setlist.eraserSetting.eraserMode <= 1) eraserMode = 1; // 笔速粗细
			else eraserMode = 2; // 固定粗细

			if (eraserMode == 0) rubbersize = setlist.eraserSetting.eraserSize * 1.5 * initialMode.pressure + drawingScale * 20.0;
			else if (eraserMode == 1) rubbersize = drawingScale * 20.0;
			else rubbersize = setlist.eraserSetting.eraserSize;
		}
		// TODO 橡皮 OC 平滑和全套橡皮粗细管理模块

		//首次绘制
		{
			GraphicsPath path;
			path.AddEllipse(float(pointInfo.previousX - rubbersize / 2.0f), float(pointInfo.previousY - rubbersize / 2.0f), float(rubbersize), float(rubbersize));

			Region region(&path);
			eraser.SetClip(&region, CombineModeReplace);

			std::unique_lock<std::shared_mutex> lock1(StrokeBackImageSm);
			eraser.Clear(Color(0, 0, 0, 0));
			lock1.unlock();

			eraser.ResetClip();

			std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
			for (const auto& [point, value] : extreme_point)
			{
				if (value == true && region.IsVisible(point.first, point.second))
				{
					extreme_point[{point.first, point.second}] = false;
				}
			}
			LockExtremePointSm.unlock();

			hiex::EasyX_Gdiplus_Ellipse(pointInfo.previousX - (float)(rubbersize) / 2, pointInfo.previousY - (float)(rubbersize) / 2, (float)rubbersize, (float)rubbersize, RGBA(130, 130, 130, 200), 3, true, SmoothingModeHighQuality, Canvas);
		}

		// 进入绘制刷新队列
		{
			multiStrokeImage->alpha = 255;

			unique_lock lockStrokeImageListSm(StrokeImageListSm);
			StrokeImageList.emplace_back(multiStrokeImage);
			lockStrokeImageListSm.unlock();
		}

		while (1)
		{
			// 确认触摸点存在
			{
				shared_lock<shared_mutex> lockPointPosSm(touchPosSm);
				{
					if (TouchPos.find(pid) == TouchPos.end())
					{
						lockPointPosSm.unlock();
						break;
					}
					mode = TouchPos[pid];
				}
				lockPointPosSm.unlock();

				shared_lock lockPointListSm(pointListSm);
				auto it = std::find(TouchList.begin(), TouchList.end(), pid);
				lockPointListSm.unlock();
				if (it == TouchList.end()) break;
			}
			// 获取书写速度
			{
				shared_lock lockTouchSpeedSm(touchSpeedSm);
				speed = TouchSpeed[pid];
				lockTouchSpeedSm.unlock();
			}

			pointInfo.x = mode.pt.x, pointInfo.y = mode.pt.y;

			// 过程智能橡皮粗细
			{
				if (eraserMode == 0) rubbersize = setlist.eraserSetting.eraserSize * 1.5 * mode.pressure + drawingScale * 20.0;
				else if (eraserMode == 1)
				{
					if (setlist.paintDevice == 1)
					{
						// 鼠标和手写笔
						if (speed <= 30) trubbersize = max(25.0, speed * 2.33 + 2.33) * drawingScale;
						else trubbersize = min(200.0, speed + 30) * drawingScale;
					}
					else
					{
						// 触摸设备
						if (speed <= 20) trubbersize = max(25.0, speed * 2.33 + 13.33) * drawingScale;
						else trubbersize = min(200.0, 3.0 * speed) * drawingScale;
					}
				}
				else rubbersize = setlist.eraserSetting.eraserSize;
			}

			if (trubbersize == -1) trubbersize = rubbersize;
			if (rubbersize < trubbersize) rubbersize = rubbersize + max(0.1, (trubbersize - rubbersize) / 50);
			else if (rubbersize > trubbersize) rubbersize = rubbersize + min(-0.1, (trubbersize - rubbersize) / 50);

			if ((mode.pt.x == pointInfo.previousX && mode.pt.y == pointInfo.previousY))
			{
				// 擦除
				GraphicsPath path;
				path.AddEllipse(float(pointInfo.previousX - rubbersize / 2.0f), float(pointInfo.previousY - rubbersize / 2.0f), float(rubbersize), float(rubbersize));

				Region region(&path);
				eraser.SetClip(&region, CombineModeReplace);

				unique_lock lockStrokeBackImageSm(StrokeBackImageSm);
				eraser.Clear(Color(0, 0, 0, 0));
				lockStrokeBackImageSm.unlock();

				eraser.ResetClip();

				// 去除智能绘图吸附点（后续修改）
				unique_lock lockExtremePointSm(ExtremePointSm);
				for (const auto& [point, value] : extreme_point)
				{
					if (value == true && region.IsVisible(point.first, point.second))
					{
						extreme_point[{point.first, point.second}] = false;
					}
				}
				lockExtremePointSm.unlock();

				// 绘制橡皮外框
				unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
				SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
				hiex::EasyX_Gdiplus_Ellipse(pointInfo.x - (float)(rubbersize) / 2, pointInfo.y - (float)(rubbersize) / 2, (float)rubbersize, (float)rubbersize, RGBA(130, 130, 130, 200), 3, true, SmoothingModeHighQuality, Canvas);
				lockMultiStrokeImage.unlock();
			}
			else
			{
				// 擦除
				GraphicsPath path;
				path.AddLine(pointInfo.previousX, pointInfo.previousY, pointInfo.x, pointInfo.y);

				Pen pen(Color(0, 0, 0, 0), Gdiplus::REAL(rubbersize));
				pen.SetStartCap(LineCapRound);
				pen.SetEndCap(LineCapRound);

				GraphicsPath* widenedPath = path.Clone();
				widenedPath->Widen(&pen);
				Region region(widenedPath);
				eraser.SetClip(&region, CombineModeReplace);

				std::unique_lock<std::shared_mutex> lock1(StrokeBackImageSm);
				eraser.Clear(Color(0, 0, 0, 0));
				lock1.unlock();

				eraser.ResetClip();
				delete widenedPath;

				// 去除智能绘图吸附点（后续修改）
				unique_lock lockExtremePointSm(ExtremePointSm);
				for (const auto& [point, value] : extreme_point)
				{
					if (value == true && region.IsVisible(point.first, point.second))
					{
						extreme_point[{point.first, point.second}] = false;
					}
				}
				lockExtremePointSm.unlock();

				// 绘制橡皮外框
				unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
				SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
				hiex::EasyX_Gdiplus_Ellipse(pointInfo.x - (float)(rubbersize) / 2, pointInfo.y - (float)(rubbersize) / 2, (float)rubbersize, (float)rubbersize, RGBA(130, 130, 130, 200), 3, true, SmoothingModeHighQuality, Canvas);
				lockMultiStrokeImage.unlock();
			}

			pointInfo.previousX = pointInfo.x, pointInfo.previousY = pointInfo.y;
		}

		unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
		SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
		lockMultiStrokeImage.unlock();
	}
	else if (stateModeSelect == StateModeSelectEnum::ATDrawShape)
	{
		pointInfo.x = pointInfo.previousX, pointInfo.y = pointInfo.previousY;

		// 进入绘制刷新队列
		{
			multiStrokeImage->alpha = 255;

			unique_lock lockStrokeImageListSm(StrokeImageListSm);
			StrokeImageList.emplace_back(multiStrokeImage);
			lockStrokeImageListSm.unlock();
		}

	DelayStraighteningTarget:

		clock_t tRecord = clock();
		while (1)
		{
			// 确认触摸点存在
			{
				shared_lock<shared_mutex> lockPointPosSm(touchPosSm);
				{
					if (TouchPos.find(pid) == TouchPos.end())
					{
						lockPointPosSm.unlock();
						break;
					}
					mode = TouchPos[pid];
				}
				lockPointPosSm.unlock();

				shared_lock lockPointListSm(pointListSm);
				auto it = std::find(TouchList.begin(), TouchList.end(), pid);
				lockPointListSm.unlock();
				if (it == TouchList.end()) break;
			}
			// 过滤未动触摸点
			{
				if (mode.pt.x == pointInfo.previousX && mode.pt.y == pointInfo.previousY)
				{
					if (setlist.performanceSetting.superDraw) this_thread::yield();
					else this_thread::sleep_for(chrono::milliseconds(1));

					continue;
				}
			}

			if (stateInfo.Shape.ModeSelect == ShapeModeSelectEnum::ATDrawShapeStraightLine1)
			{
				pointInfo.x = mode.pt.x, pointInfo.y = mode.pt.y;

				Pen pen(hiex::ConvertToGdiplusColor(stateInfo.Pen.Brush1.color, false));
				pen.SetWidth(Gdiplus::REAL(stateInfo.Pen.Brush1.width));
				pen.SetStartCap(LineCapRound);
				pen.SetEndCap(LineCapRound);

				// 绘制直线
				unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
				SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
				graphics.DrawLine(&pen, pointInfo.previousX, pointInfo.previousY, pointInfo.x, pointInfo.y);
				lockMultiStrokeImage.unlock();
			}
			else if (stateInfo.Shape.ModeSelect == ShapeModeSelectEnum::ATDrawShapeRectangle1)
			{
				pointInfo.x = mode.pt.x, pointInfo.y = mode.pt.y;

				int rectangle_x = min(pointInfo.previousX, pointInfo.x), rectangle_y = min(pointInfo.previousY, pointInfo.y);
				int rectangle_heigth = abs(pointInfo.previousX - pointInfo.x) + 1, rectangle_width = abs(pointInfo.previousY - pointInfo.y) + 1;

				// 绘制矩形
				unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
				SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
				hiex::EasyX_Gdiplus_RoundRect((float)rectangle_x, (float)rectangle_y, (float)rectangle_heigth, (float)rectangle_width, 3, 3, stateInfo.Pen.Brush1.color, stateInfo.Pen.Brush1.width, false, SmoothingModeHighQuality, Canvas);
				lockMultiStrokeImage.unlock();
			}

			// 防止写锁过快导致无法读锁（待修改）
			{
				if (tRecord)
				{
					int delay = 1000 / 24 - (clock() - tRecord);
					if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
				}
				tRecord = clock();
			}
		}

		//智能绘图：端点吸附
		{
			if (stateInfo.Shape.ModeSelect == ShapeModeSelectEnum::ATDrawShapeStraightLine1)
			{
				if (EuclideanDistance({ pointInfo.previousX, pointInfo.previousY }, { pointInfo.x, pointInfo.y }) / drawingScale >= 120)
				{
					Point start(pointInfo.previousX, pointInfo.previousY), end(pointInfo.x, pointInfo.y);

					//端点匹配
					if (setlist.pointAdsorption)
					{
						//起点匹配
						{
							Point start_target = start;
							double distance = 10 * drawingScale;

							std::shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { start.X,start.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { start.X,start.Y });
										start_target = { point.first,point.second };
									}
								}
							}
							LockExtremePointSm.unlock();

							start = start_target;
						}
						//终点匹配
						{
							Point end_target = end;
							double distance = 10 * drawingScale;

							std::shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { end.X,end.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { end.X,end.Y });
										end_target = { point.first,point.second };
									}
								}
							}
							LockExtremePointSm.unlock();

							end = end_target;
						}
					}

					std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
					extreme_point[{start.X, start.Y}] = extreme_point[{end.X, end.Y}] = true;
					LockExtremePointSm.unlock();

					Pen pen(hiex::ConvertToGdiplusColor(RGBA(0, 0, 0, 255), false));
					pen.SetStartCap(LineCapRound);
					pen.SetEndCap(LineCapRound);

					pen.SetColor(hiex::ConvertToGdiplusColor(stateInfo.Pen.Brush1.color, false));
					pen.SetWidth(stateInfo.Pen.Brush1.width);

					unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
					SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
					graphics.DrawLine(&pen, start.X, start.Y, end.X, end.Y);
					lockMultiStrokeImage.unlock();
				}
			}
			else if (stateInfo.Shape.ModeSelect == ShapeModeSelectEnum::ATDrawShapeRectangle1)
			{
				//端点匹配
				if ((pointInfo.x != pointInfo.previousX || pointInfo.y != pointInfo.previousY))
				{
					Point l1 = Point(pointInfo.previousX, pointInfo.previousY);
					Point l2 = Point(pointInfo.previousX, pointInfo.y);
					Point r1 = Point(pointInfo.x, pointInfo.previousY);
					Point r2 = Point(pointInfo.x, pointInfo.y);

					//端点匹配
					if (setlist.pointAdsorption)
					{
						{
							Point idx = l1;
							double distance = 10 * drawingScale;

							std::shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { l1.X,l1.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { l1.X,l1.Y });
										idx = { point.first,point.second };
									}
								}
							}
							LockExtremePointSm.unlock();

							l1 = idx;

							l2.X = l1.X;
							r1.Y = l1.Y;
						}
						{
							Point idx = l2;
							double distance = 10 * drawingScale;

							std::shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { l2.X,l2.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { l2.X,l2.Y });
										idx = { point.first,point.second };
									}
								}
							}
							LockExtremePointSm.unlock();

							l2 = idx;

							l1.X = l2.X;
							r2.Y = l2.Y;
						}
						{
							Point idx = r1;
							double distance = 10 * drawingScale;
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { r1.X,r1.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { r1.X,r1.Y });
										idx = { point.first,point.second };
									}
								}
							}
							r1 = idx;

							r2.X = r1.X;
							l1.Y = r1.Y;
						}
						{
							Point idx = r2;
							double distance = 10 * drawingScale;
							for (const auto& [point, value] : extreme_point)
							{
								if (value == true)
								{
									if (EuclideanDistance({ point.first,point.second }, { r2.X,r2.Y }) <= distance)
									{
										distance = EuclideanDistance({ point.first,point.second }, { r2.X,r2.Y });
										idx = { point.first,point.second };
									}
								}
							}
							r2 = idx;

							r1.X = r2.X;
							r2.Y = r2.Y;
						}
					}

					unique_lock lockExtremePointSm(ExtremePointSm);
					extreme_point[{l1.X, l1.Y}] = true;
					extreme_point[{l2.X, l2.Y}] = true;
					extreme_point[{r1.X, r1.Y}] = true;
					extreme_point[{r2.X, r2.Y}] = true;
					lockExtremePointSm.unlock();

					int x = min(l1.X, r2.X);
					int y = min(l1.Y, r2.Y);
					int w = abs(l1.X - r2.X) + 1;
					int h = abs(l1.Y - r2.Y) + 1;

					unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
					SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
					hiex::EasyX_Gdiplus_RoundRect((float)x, (float)y, (float)w, (float)h, 3, 3, stateInfo.Pen.Brush1.color, stateInfo.Pen.Brush1.width, false, SmoothingModeHighQuality, Canvas);
					lockMultiStrokeImage.unlock();
				}
			}
		}
	}
	else if (stateModeSelect == StateModeSelectEnum::ATDrawTouchTest)
	{
		// 触摸调测

		// 进入绘制刷新队列
		{
			multiStrokeImage->alpha = 255;

			unique_lock lockStrokeImageListSm(StrokeImageListSm);
			StrokeImageList.emplace_back(multiStrokeImage);
			lockStrokeImageListSm.unlock();
		}

		while (1)
		{
			// 确认触摸点存在
			{
				shared_lock<shared_mutex> lockPointPosSm(touchPosSm);
				{
					if (TouchPos.find(pid) == TouchPos.end())
					{
						lockPointPosSm.unlock();
						break;
					}
					mode = TouchPos[pid];
				}
				lockPointPosSm.unlock();

				shared_lock lockPointListSm(pointListSm);
				auto it = std::find(TouchList.begin(), TouchList.end(), pid);
				lockPointListSm.unlock();
				if (it == TouchList.end()) break;
			}
			// 过滤未动触摸点
			if (mode.pt.x == pointInfo.previousX && mode.pt.y == pointInfo.previousY)
			{
				if (setlist.performanceSetting.superDraw) this_thread::yield();
				else this_thread::sleep_for(chrono::milliseconds(1));

				continue;
			}

			// 绘制
			{
				pointInfo.x = mode.pt.x, pointInfo.y = mode.pt.y;

				unique_lock lockMultiStrokeImage(multiStrokeImage->sm);

				SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);

				if (mode.touchWidth != 0ll && mode.touchHeight != 0ll)
					hiex::EasyX_Gdiplus_Rectangle(pointInfo.x - static_cast<float>(mode.touchWidth) / 2.0f, pointInfo.y - static_cast<float>(mode.touchHeight) / 2.0f, static_cast<float>(mode.touchWidth) + 1.0f, static_cast<float>(mode.touchHeight) + 1.0f, RGBA(255, 0, 0, 255), 3.0f, true, SmoothingModeHighQuality, Canvas);
				hiex::EasyX_Gdiplus_Ellipse(pointInfo.x - 15.0f, pointInfo.y - 15.0f, 31.0f, 31.0f, RGBA(0, 255, 0, 255), 2.0f, true, SmoothingModeHighQuality, Canvas);
				{
					wstring text = to_wstring(mode.touchWidth) + L"px * " + to_wstring(mode.touchHeight) + L"px";

					Gdiplus::Font gp_font(&HarmonyOS_fontFamily, 24.0f, FontStyleRegular, UnitPixel);
					SolidBrush WordBrush(Gdiplus::Color(255, 255, 0, 0));
					graphics.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);

					RECT words_rect;
					{
						words_rect.left = static_cast<LONG>(pointInfo.x - static_cast<float>(mode.touchWidth) / 2.0f);
						words_rect.top = static_cast<LONG>(pointInfo.y + static_cast<float>(mode.touchHeight) / 2.0f + 5);
						words_rect.right = static_cast<LONG>(pointInfo.x + 200);
						words_rect.bottom = static_cast<LONG>(pointInfo.y + 200);
					}

					graphics.DrawString(text.c_str(), -1, &gp_font, hiex::RECTToRectF(words_rect), &stringFormat_left, &WordBrush);
				}

				lockMultiStrokeImage.unlock();

				pointInfo.previousX = pointInfo.x, pointInfo.previousY = pointInfo.y;
			}
		}

		unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
		SetImageColor(*Canvas, RGBA(0, 0, 0, 0), true);
		lockMultiStrokeImage.unlock();
	}

	// 退出绘制刷新队列
	unique_lock lockMultiStrokeImage(multiStrokeImage->sm);
	{
		if (stateInfo.StateModeSelect == StateModeSelectEnum::ATDrawPen) multiStrokeImage->endMode = 1;
		else if (stateInfo.StateModeSelect == StateModeSelectEnum::ATDrawEraser) multiStrokeImage->endMode = 2;
		else if (stateInfo.StateModeSelect == StateModeSelectEnum::ATDrawShape) multiStrokeImage->endMode = 1;
		else if (stateInfo.StateModeSelect == StateModeSelectEnum::ATDrawTouchTest) multiStrokeImage->endMode = 2;
	}
	lockMultiStrokeImage.unlock();

	// 删除触摸点
	unique_lock lockPointPosSm(touchPosSm);
	if (TouchPos.find(pid) != TouchPos.end()) TouchPos.erase(pid);
	lockPointPosSm.unlock();
}
// 画布清空（橡皮清空链路专用，不切换选择态）
void ATRDrawCanvasClear()
{
	canvasClearRequest = true;
}

void DrawpadDrawing()
{
	AnyThingDraw::Thread::StatusGuard guard("DrawpadDrawing");

	// 设置BLENDFUNCTION结构体
	BLENDFUNCTION blend;
	blend.BlendOp = AC_SRC_OVER;
	blend.BlendFlags = 0;
	blend.SourceConstantAlpha = 255; // 设置透明度，0为全透明，255为不透明
	blend.AlphaFormat = AC_SRC_ALPHA; // 使用源图像的alpha通道
	HDC hdcScreen = GetDC(NULL);
	// 调用UpdateLayeredWindow函数更新窗口
	POINT ptSrc = { 0,0 };
	SIZE sizeWnd = { GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
	POINT ptDst = { 0,0 }; // 设置窗口位置
	UPDATELAYEREDWINDOWINFO ulwi = { 0 };
	ulwi.cbSize = sizeof(ulwi);
	ulwi.hdcDst = hdcScreen;
	ulwi.pptDst = &ptDst;
	ulwi.psize = &sizeWnd;
	ulwi.pptSrc = &ptSrc;
	ulwi.crKey = 0;
	ulwi.pblend = &blend;
	ulwi.dwFlags = ULW_ALPHA;

	while (!(GetWindowLong(drawpad_window, GWL_EXSTYLE) & WS_EX_LAYERED))
	{
		SetWindowLong(drawpad_window, GWL_EXSTYLE, GetWindowLong(drawpad_window, GWL_EXSTYLE) | WS_EX_LAYERED);
		if (GetWindowLong(drawpad_window, GWL_EXSTYLE) & WS_EX_LAYERED) break;

		this_thread::sleep_for(chrono::milliseconds(10));
	}
	while (!(GetWindowLong(drawpad_window, GWL_EXSTYLE) & WS_EX_NOACTIVATE))
	{
		SetWindowLong(drawpad_window, GWL_EXSTYLE, GetWindowLong(drawpad_window, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
		if (GetWindowLong(drawpad_window, GWL_EXSTYLE) & WS_EX_NOACTIVATE) break;

		this_thread::sleep_for(chrono::milliseconds(10));
	}

	window_background.Resize(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
	drawpad.Resize(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));

	SetImageColor(window_background, RGBA(0, 0, 0, 0), true);
	SetImageColor(drawpad, RGBA(0, 0, 0, 0), true);
	{
		ulwi.hdcSrc = GetImageHDC(&window_background);
		UpdateLayeredWindowIndirect(drawpad_window, &ulwi);
	}
	ATDrawWindowsIsVisible.drawpadWindow = true;

	chrono::high_resolution_clock::time_point reckon;
	for (;;)
	{
		// 橡皮清空：直接清空当前画布，不经过选择态
		if (canvasClearRequest)
		{
			canvasClearRequest = false;
			SetImageColor(drawpad, RGBA(0, 0, 0, 0), true);
			deque<RecallStruct>(RecallImage).swap(RecallImage);
			RecallImagePeak = 0;
			FirstDraw = true;
			recall_image_recond = 0;
			recall_image_reference = 0;
			current_record_pointer = 0;
			reference_record_pointer = 0;
			extreme_point.clear();
			if (PptInfoState.TotalPage != -1)
			{
				PptImg.IsSaved[PptInfoState.CurrentPage] = false;
				PptImg.Image.erase(PptInfoState.CurrentPage);
				PptImg.IsSave = true;
			}
			SetImageColor(window_background, RGBA(0, 0, 0, 1), true);
			hiex::TransparentImage(&window_background, 0, 0, &drawpad);
			ulwi.hdcSrc = GetImageHDC(&window_background);
			UpdateLayeredWindowIndirect(drawpad_window, &ulwi);
		}

		reckon = chrono::high_resolution_clock::now();

		for (;;)
		{
			if (stateMode.StateModeSelect == StateModeSelectEnum::ATDrawSelection)
			{
			ChooseEnd:
				{
					SetImageColor(window_background, RGBA(0, 0, 0, 0), true);

					ulwi.hdcSrc = GetImageHDC(&window_background);
					UpdateLayeredWindowIndirect(drawpad_window, &ulwi);

					if (setlist.regularSetting.avoidFullScreen)
						SetWindowPos(drawpad_window, NULL, MainMonitor.rcMonitor.left, MainMonitor.rcMonitor.top, MainMonitor.MonitorWidth, MainMonitor.MonitorHeight - 1, SWP_NOZORDER | SWP_NOACTIVATE);
				}

				IMAGE empty_drawpad = CreateImageColor(drawpad.getwidth(), drawpad.getheight(), RGBA(0, 0, 0, 0), true);
				if (reference_record_pointer == current_record_pointer && !CompareImagesWithBuffer(&empty_drawpad, &drawpad))
				{
					if (RecallImage.empty())
					{
						if (recall_image_reference > recall_image_recond) recall_image_recond++;
						else recall_image_recond = recall_image_reference = recall_image_reference + 1;

						std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
						std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

						RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond, recall_image_reference) });
						RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

						LockExtremePointSm.unlock();
						LockStrokeBackImageSm.unlock();
					}
					else if (!RecallImage.empty() && !CompareImagesWithBuffer(&drawpad, &RecallImage.back().img))
					{
						bool save_recond = false;
						if (recall_image_reference > recall_image_recond) recall_image_recond++;
						else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;

						std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
						std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

						RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond, recall_image_reference) });
						RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

						if (RecallImage.size() > 10)
						{
							while (RecallImage.size() > 10)
							{
								if (RecallImage.front().type == 1)
								{
									current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
								}
								RecallImage.pop_front();
							}
						}

						LockExtremePointSm.unlock();
						LockStrokeBackImageSm.unlock();
					}
				}

				if (!RecallImage.empty() && !CompareImagesWithBuffer(&empty_drawpad, &RecallImage.back().img))
				{

					std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
					std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

					extreme_point.clear();
					RecallImage.back().type = 1;
					RecallImage.push_back({ empty_drawpad, extreme_point, 2, make_pair(0,0) });
					RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

					if (RecallImage.size() > 10)
					{
						while (RecallImage.size() > 10)
						{
							if (RecallImage.front().type == 1)
							{
								current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
							}
							RecallImage.pop_front();
						}
					}

					LockExtremePointSm.unlock();
					LockStrokeBackImageSm.unlock();
				}
				else if (!RecallImage.empty())
				{
					std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);

					RecallImage.back().recond = make_pair(0, 0);

					LockStrokeBackImageSm.unlock();
				}

				if (offSignal) goto DrawpadDrawingEnd;

				if (RecallImage.size() >= 1 && PptInfoStateBuffer.TotalPage != -1)
				{
					if (!CompareImagesWithBuffer(&empty_drawpad, &drawpad))
					{
						PptImg.IsSave = true;
						PptImg.IsSaved[PptInfoStateBuffer.CurrentPage] = true;

						PptImg.Image[PptInfoStateBuffer.CurrentPage] = drawpad;
					}
				}
				recall_image_recond = 0, FirstDraw = true;
				current_record_pointer = reference_record_pointer;
				RecallImageManipulated = std::chrono::high_resolution_clock::time_point();

				stateMode.StateModeSelectEcho = StateModeSelectEnum::ATDrawSelection;

				timeEndPeriod(1);

				int ppt_switch_count = 0;
				while (stateMode.StateModeSelect == StateModeSelectEnum::ATDrawSelection)
				{
					this_thread::sleep_for(chrono::milliseconds(50));

					if (PptInfoStateBuffer.CurrentPage != PptInfoState.CurrentPage) PptInfoStateBuffer.CurrentPage = PptInfoState.CurrentPage, ppt_switch_count++;
					PptInfoStateBuffer.TotalPage = PptInfoState.TotalPage;

					if (offSignal) goto DrawpadDrawingEnd;
				}

				// 设置全局高精度
				timeBeginPeriod(1);

				{
					if (PptInfoStateBuffer.TotalPage != -1 && ppt_switch_count != 0 && PptImg.IsSaved[PptInfoStateBuffer.CurrentPage])
					{
						drawpad = PptImg.Image[PptInfoStateBuffer.CurrentPage];
					}
					else if (!reserve_drawpad) SetImageColor(drawpad, RGBA(0, 0, 0, 0), true);
					reserve_drawpad = false;

					SetImageColor(window_background, RGBA(0, 0, 0, 1), true);
					hiex::TransparentImage(&window_background, 0, 0, &drawpad);

					if (setlist.regularSetting.avoidFullScreen) SetWindowPos(drawpad_window, NULL, MainMonitor.rcMonitor.left, MainMonitor.rcMonitor.top, MainMonitor.MonitorWidth, MainMonitor.MonitorHeight, SWP_NOZORDER | SWP_NOACTIVATE);

					ulwi.hdcSrc = GetImageHDC(&window_background);
					UpdateLayeredWindowIndirect(drawpad_window, &ulwi);
				}

				unique_lock<shared_mutex> lockPointPosSm(touchPosSm);
				TouchPos.clear();
				lockPointPosSm.unlock();
				unique_lock lockPointListSm(pointListSm);
				TouchList.clear();
				lockPointListSm.unlock();
				unique_lock<shared_mutex> lockPointTempSm(touchTempSm);
				TouchTemp.clear();
				lockPointTempSm.unlock();
			}
			if (penetrate.select == true)
			{
				if (setlist.regularSetting.avoidFullScreen) SetWindowPos(drawpad_window, NULL, MainMonitor.rcMonitor.left, MainMonitor.rcMonitor.top, MainMonitor.MonitorWidth, MainMonitor.MonitorHeight - 1, SWP_NOZORDER | SWP_NOACTIVATE);
				topWindowNow = true;

				LONG nRet = GetWindowLongPtrW(drawpad_window, GWL_EXSTYLE);
				nRet |= WS_EX_TRANSPARENT;
				SetWindowLongPtrW(drawpad_window, GWL_EXSTYLE, nRet);

				timeEndPeriod(1);

				while (1)
				{
					int temp_currentpage = PptInfoState.CurrentPage, temp_totalpage = PptInfoState.TotalPage;
					if (PptInfoStateBuffer.CurrentPage != temp_currentpage || PptInfoStateBuffer.TotalPage != temp_totalpage)
					{
						if (pptComSetlist.fixedHandWriting && PptInfoStateBuffer.CurrentPage != temp_currentpage && PptInfoStateBuffer.TotalPage == temp_totalpage)
						{
							IMAGE empty_drawpad = CreateImageColor(drawpad.getwidth(), drawpad.getheight(), RGBA(0, 0, 0, 0), true);
							if (reference_record_pointer == current_record_pointer && !CompareImagesWithBuffer(&empty_drawpad, &drawpad))
							{
								if (RecallImage.empty())
								{
									bool save_recond = false;
									if (recall_image_reference > recall_image_recond) recall_image_recond++;
									else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;

									std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
									std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

									RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond, recall_image_reference) });
									RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

									LockExtremePointSm.unlock();
									LockStrokeBackImageSm.unlock();
								}
								else if (!RecallImage.empty() && !CompareImagesWithBuffer(&drawpad, &RecallImage.back().img))
								{
									if (!PptImg.IsSaved[PptInfoStateBuffer.CurrentPage] || !CompareImagesWithBuffer(&drawpad, &PptImg.Image[PptInfoStateBuffer.CurrentPage]))
									{
										bool save_recond = false;
										if (recall_image_reference > recall_image_recond) recall_image_recond++;
										else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;
									}

									std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
									std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

									RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond, recall_image_reference) });
									RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

									if (RecallImage.size() > 10)
									{
										while (RecallImage.size() > 10)
										{
											if (RecallImage.front().type == 1)
											{
												current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
											}
											RecallImage.pop_front();
										}
									}

									LockExtremePointSm.unlock();
									LockStrokeBackImageSm.unlock();
								}
							}

							if (!RecallImage.empty() && !CompareImagesWithBuffer(&empty_drawpad, &RecallImage.back().img))
							{
								std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
								std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

								PptImg.IsSave = true;
								PptImg.IsSaved[PptInfoStateBuffer.CurrentPage] = true;
								PptImg.Image[PptInfoStateBuffer.CurrentPage] = RecallImage.back().img;

								extreme_point.clear();
								RecallImage.back().type = 1;
								RecallImage.push_back({ empty_drawpad, extreme_point, 0, make_pair(0,0) });
								RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

								if (RecallImage.size() > 10)
								{
									while (RecallImage.size() > 10)
									{
										if (RecallImage.front().type == 1)
										{
											current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
										}
										RecallImage.pop_front();
									}
								}

								LockExtremePointSm.unlock();
								LockStrokeBackImageSm.unlock();
							}

							if (PptImg.IsSaved[temp_currentpage] == true)
							{
								drawpad = PptImg.Image[temp_currentpage];
							}
							else
							{
								if (temp_totalpage != -1) SetImageColor(drawpad, RGBA(0, 0, 0, 0), true);
							}
						}
						PptInfoStateBuffer.CurrentPage = temp_currentpage;
						PptInfoStateBuffer.TotalPage = temp_totalpage;

						{
							SetImageColor(window_background, RGBA(0, 0, 0, 1), true);
							hiex::TransparentImage(&window_background, 0, 0, &drawpad);

							ulwi.hdcSrc = GetImageHDC(&window_background);
							UpdateLayeredWindowIndirect(drawpad_window, &ulwi);
						}
					}

					this_thread::sleep_for(chrono::milliseconds(50));

					if (offSignal) goto DrawpadDrawingEnd;
					if (penetrate.select == true) continue;
					break;
				}

				// 设置全局高精度
				timeBeginPeriod(1);
				if (setlist.regularSetting.avoidFullScreen) SetWindowPos(drawpad_window, NULL, MainMonitor.rcMonitor.left, MainMonitor.rcMonitor.top, MainMonitor.MonitorWidth, MainMonitor.MonitorHeight, SWP_NOZORDER | SWP_NOACTIVATE);

				nRet = GetWindowLongPtrW(drawpad_window, GWL_EXSTYLE);
				nRet &= ~WS_EX_TRANSPARENT;
				SetWindowLongPtrW(drawpad_window, GWL_EXSTYLE, nRet);

				TouchTemp.clear();
			}

			std::shared_lock<std::shared_mutex> lock1(StrokeImageListSm);
			bool start = !StrokeImageList.empty();
			lock1.unlock();

			if (start) break;

			if (offSignal)
			{
				if (stateMode.StateModeSelect != StateModeSelectEnum::ATDrawSelection) goto ChooseEnd;
				goto DrawpadDrawingEnd;
			}

			int temp_currentpage = PptInfoState.CurrentPage, temp_totalpage = PptInfoState.TotalPage;
			if (PptInfoStateBuffer.CurrentPage != temp_currentpage || PptInfoStateBuffer.TotalPage != temp_totalpage)
			{
				if (pptComSetlist.fixedHandWriting && PptInfoStateBuffer.CurrentPage != temp_currentpage && PptInfoStateBuffer.TotalPage == temp_totalpage)
				{
					IMAGE empty_drawpad = CreateImageColor(drawpad.getwidth(), drawpad.getheight(), RGBA(0, 0, 0, 0), true);
					if (reference_record_pointer == current_record_pointer && !CompareImagesWithBuffer(&empty_drawpad, &drawpad))
					{
						if (RecallImage.empty())
						{
							bool save_recond = false;
							if (recall_image_reference > recall_image_recond) recall_image_recond++;
							else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;

							std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
							std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

							RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond, recall_image_reference) });
							RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

							LockExtremePointSm.unlock();
							LockStrokeBackImageSm.unlock();
						}
						else if (!RecallImage.empty() && !CompareImagesWithBuffer(&drawpad, &RecallImage.back().img))
						{
							if (!PptImg.IsSaved[PptInfoStateBuffer.CurrentPage] || !CompareImagesWithBuffer(&drawpad, &PptImg.Image[PptInfoStateBuffer.CurrentPage]))
							{
								bool save_recond = false;
								if (recall_image_reference > recall_image_recond) recall_image_recond++;
								else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;
							}

							std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
							std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

							RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond, recall_image_reference) });
							RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

							if (RecallImage.size() > 10)
							{
								while (RecallImage.size() > 10)
								{
									if (RecallImage.front().type == 1)
									{
										current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
									}
									RecallImage.pop_front();
								}
							}

							LockExtremePointSm.unlock();
							LockStrokeBackImageSm.unlock();
						}
					}

					if (!RecallImage.empty() && !CompareImagesWithBuffer(&empty_drawpad, &RecallImage.back().img))
					{
						std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
						std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

						PptImg.IsSave = true;
						PptImg.IsSaved[PptInfoStateBuffer.CurrentPage] = true;
						PptImg.Image[PptInfoStateBuffer.CurrentPage] = RecallImage.back().img;

						extreme_point.clear();
						RecallImage.back().type = 1;
						RecallImage.push_back({ empty_drawpad, extreme_point, 0, make_pair(0,0) });
						RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

						if (RecallImage.size() > 10)
						{
							while (RecallImage.size() > 10)
							{
								if (RecallImage.front().type == 1)
								{
									current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
								}
								RecallImage.pop_front();
							}
						}

						LockExtremePointSm.unlock();
						LockStrokeBackImageSm.unlock();
					}

					if (PptImg.IsSaved[temp_currentpage] == true)
					{
						drawpad = PptImg.Image[temp_currentpage];
					}
					else
					{
						if (temp_totalpage != -1) SetImageColor(drawpad, RGBA(0, 0, 0, 0), true);
					}
				}
				else if (PptInfoStateBuffer.TotalPage != temp_totalpage && temp_totalpage == -1)
				{
					ChangeStateModeToSelection();
				}
				PptInfoStateBuffer.CurrentPage = temp_currentpage;
				PptInfoStateBuffer.TotalPage = temp_totalpage;

				{
					SetImageColor(window_background, RGBA(0, 0, 0, 1), true);
					hiex::TransparentImage(&window_background, 0, 0, &drawpad);

					ulwi.hdcSrc = GetImageHDC(&window_background);
					UpdateLayeredWindowIndirect(drawpad_window, &ulwi);
				}
			}

			this_thread::sleep_for(chrono::milliseconds(10));
		}

		SetImageColor(window_background, RGBA(0, 0, 0, 1), true);
		std::shared_lock<std::shared_mutex> lock1(StrokeBackImageSm);
		hiex::TransparentImage(&window_background, 0, 0, &drawpad);
		lock1.unlock();

		std::shared_lock<std::shared_mutex> lock2(StrokeImageListSm);
		int siz = StrokeImageList.size();
		lock2.unlock();

		for (int currentId = 0; currentId < siz; currentId++)
		{
			std::shared_lock<std::shared_mutex> lock1(StrokeImageListSm);
			StrokeImageClass* currentStrokeImage = StrokeImageList[currentId];
			lock1.unlock();

			std::shared_lock<std::shared_mutex> lock2(currentStrokeImage->sm);

			int info = currentStrokeImage->endMode;
			hiex::TransparentImage(&window_background, 0, 0, currentStrokeImage->canvas, currentStrokeImage->alpha);

			lock2.unlock();

			if (info)
			{
				if (info == 1)
				{
					// currentStrokeImage 已经保证不会再占用了，则不需要使用同步锁了

					std::shared_lock<std::shared_mutex> lockStrokeBackImageSm(StrokeBackImageSm);
					hiex::TransparentImage(&drawpad, 0, 0, currentStrokeImage->canvas, currentStrokeImage->alpha);
					lockStrokeBackImageSm.unlock();

					delete currentStrokeImage;

					std::unique_lock<std::shared_mutex> lockStrokeImageListSm(StrokeImageListSm);
					StrokeImageList.erase(StrokeImageList.begin() + currentId--);
					lockStrokeImageListSm.unlock();

					std::shared_lock<std::shared_mutex> LockRecallImageManipulatedSm(RecallImageManipulatedSm);
					bool free = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - RecallImageManipulated).count() >= 1000;
					LockRecallImageManipulatedSm.unlock();
					if (free)
					{
						bool save_recond = false;
						if (recall_image_reference > recall_image_recond) recall_image_recond++;
						else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;

						std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
						std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

						RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond,recall_image_reference) });
						RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);

						if (RecallImage.size() > 10)
						{
							while (RecallImage.size() > 10)
							{
								if (RecallImage.front().type == 1)
								{
									current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
								}
								RecallImage.pop_front();
							}
						}

						LockExtremePointSm.unlock();
						LockStrokeBackImageSm.unlock();

						std::unique_lock<std::shared_mutex> LockRecallImageManipulatedSm(RecallImageManipulatedSm);
						RecallImageManipulated = std::chrono::high_resolution_clock::now();
						LockRecallImageManipulatedSm.unlock();
					}
				}
				else if (info == 2)
				{
					delete currentStrokeImage;

					std::unique_lock<std::shared_mutex> lockStrokeImageListSm(StrokeImageListSm);
					StrokeImageList.erase(StrokeImageList.begin() + currentId--);
					lockStrokeImageListSm.unlock();

					std::shared_lock<std::shared_mutex> LockRecallImageManipulatedSm(RecallImageManipulatedSm);
					bool free = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - RecallImageManipulated).count() >= 1000;
					LockRecallImageManipulatedSm.unlock();
					if (free)
					{
						bool save_recond = false;
						if (recall_image_reference > recall_image_recond) recall_image_recond++;
						else recall_image_recond = recall_image_reference = recall_image_reference + 1, save_recond = true;

						bool save = false;
						if (!RecallImage.empty())
						{
							std::shared_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
							save = !CompareImagesWithBuffer(&drawpad, &RecallImage.back().img);
							LockStrokeBackImageSm.unlock();
						}
						else
						{
							IMAGE empty_drawpad = CreateImageColor(drawpad.getwidth(), drawpad.getheight(), RGBA(0, 0, 0, 0), true);
							save = !CompareImagesWithBuffer(&drawpad, &empty_drawpad);
						}
						if (save)
						{

							std::unique_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
							std::unique_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);

							RecallImage.push_back({ drawpad, extreme_point, 0, make_pair(recall_image_recond,recall_image_reference) });
							RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);
							if (RecallImage.size() > 10)
							{
								while (RecallImage.size() > 10)
								{
									if (RecallImage.front().type == 1)
									{
										current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);
									}
									RecallImage.pop_front();
								}
							}

							LockExtremePointSm.unlock();
							LockStrokeBackImageSm.unlock();

							std::unique_lock<std::shared_mutex> LockRecallImageManipulatedSm(RecallImageManipulatedSm);
							RecallImageManipulated = std::chrono::high_resolution_clock::now();
							LockRecallImageManipulatedSm.unlock();
						}
					}
				}
			}

			std::shared_lock<std::shared_mutex> lock3(StrokeImageListSm);
			siz = StrokeImageList.size();
			lock3.unlock();
		}

		ulwi.hdcSrc = GetImageHDC(&window_background);
		UpdateLayeredWindowIndirect(drawpad_window, &ulwi);

		//帧率锁
		{
			double delay = 1000.0 / static_cast<double>(setlist.performanceSetting.drawpadFps) - chrono::duration<double, std::milli>(chrono::high_resolution_clock::now() - reckon).count();
			if (delay >= 1.0) std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(delay)));
		}
	}

DrawpadDrawingEnd:
	return;
}
int drawpad_main()
{
	AnyThingDraw::Thread::StatusGuard guard("drawpad_main");

	// 窗口初始化
	{
		{
			/*
			if (IsWindows8OrGreater())
			{
				HMODULE hUser32 = LoadLibrary(TEXT("user32.dll"));
				if (hUser32)
				{
					pGetPointerFrameTouchInfo = (GetPointerFrameTouchInfoType)GetProcAddress(hUser32, "GetPointerFrameTouchInfo");
					uGetPointerFrameTouchInfo = true;
					//当完成使用时, 可以调用 FreeLibrary(hUser32);
				}
			}
			*/

			//hiex::SetWndProcFunc(drawpad_window, WndProc);
		}

		DisableResizing(drawpad_window, true);//禁止窗口拉伸
		SetWindowLong(drawpad_window, GWL_STYLE, GetWindowLong(drawpad_window, GWL_STYLE) & ~WS_CAPTION);//隐藏标题栏
		SetWindowPos(drawpad_window, NULL, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_DRAWFRAME);
		SetWindowLong(drawpad_window, GWL_EXSTYLE, WS_EX_TOOLWINDOW);//隐藏任务栏

		SetWindowPos(drawpad_window, NULL, MainMonitor.rcMonitor.left, MainMonitor.rcMonitor.top, MainMonitor.MonitorWidth, MainMonitor.MonitorHeight, SWP_NOZORDER | SWP_NOACTIVATE);
	}

	// 设置自定义窗口消息回调
	hiex::SetWndProcFunc(drawpad_window, DrawpadMsgCallback);

	//初始化数值
	{
		//屏幕快照处理
// LoadDrawpad(); // 历史画布功能已删除

		drawingScale = GetDrawingScale();
		stopTimingError = GetStopTimingError();
		stateMode.Pen.Brush1.widthPreset = round(4.0f * drawingScale);
		stateMode.Pen.Highlighter1.widthPreset = round(35.0f * drawingScale);

		if (setlist.presetSetting.autoDefaultWidth)
		{
			stateMode.Pen.Brush1.width = stateMode.Pen.Brush1.widthPreset;
			stateMode.Pen.Highlighter1.width = stateMode.Pen.Highlighter1.widthPreset;
		}
		else
		{
			stateMode.Pen.Brush1.width = round(setlist.presetSetting.defaultBrush1Width);
			stateMode.Pen.Highlighter1.width = round(setlist.presetSetting.defaultHighlighter1Width);
		}
		GetMemory();
		CheckDailyRefresh();

		// TODO: 后续独立进形状类
		stateMode.Shape.StraightLine1.width = stateMode.Pen.Brush1.width;
		stateMode.Shape.Rectangle1.width = stateMode.Pen.Brush1.width;
	}

	thread DrawpadDrawing_thread(DrawpadDrawing);
	DrawpadDrawing_thread.detach();
	thread DrawpadInstallHookThread(DrawpadInstallHook);
	DrawpadInstallHookThread.detach();
	thread(KeyboardInteraction).detach();
	{
		SetImageColor(alpha_drawpad, RGBA(0, 0, 0, 0), true);

		// 启动绘图库程序
		hiex::Gdiplus_Try_Starup();

		// 落笔预备
		ResetPrepareCanvas();

		while (!offSignal)
		{
			if (stateMode.StateModeSelect == StateModeSelectEnum::ATDrawSelection || penetrate.select == true)
			{
				this_thread::sleep_for(chrono::milliseconds(100));
				continue;
			}

			while (1)
			{
				std::shared_lock<std::shared_mutex> LockPointTempSm(touchTempSm);
				bool start = !TouchTemp.empty();
				LockPointTempSm.unlock();
				if (start)
				{
					shared_lock<shared_mutex> LockdrawWaitingSm(drawWaitingSm);
					bool start = !drawWaiting;
					LockdrawWaitingSm.unlock();
				}

				//开始绘图
				if (start)
				{
					StateModeSelectEnum nextPointMode = stateMode.StateModeSelect;

					shared_lock<shared_mutex> lock1(touchTempSm);
					TouchInfo touchPoint = TouchTemp.front();
					lock1.unlock();
					if (nextPointMode != StateModeSelectEnum::ATDrawTouchTest)
					{
						if (touchPoint.mode.isInvertedCursor || touchPoint.mode.type == 3) nextPointMode = StateModeSelectEnum::ATDrawEraser;
					}

					if (int(state) == 1 && nextPointMode == StateModeSelectEnum::ATDrawEraser && setlist.RubberRecover) target_status = 0;
					else if (int(state) == 1 && nextPointMode == StateModeSelectEnum::ATDrawPen && setlist.BrushRecover) target_status = 0;

					// 颜色和粗细选择等需要缩回
					else if (int(state) == 1 && nextPointMode == StateModeSelectEnum::ATDrawPen && state != 1.0) state = 1.0;

					if (current_record_pointer != reference_record_pointer)
					{
						current_record_pointer = reference_record_pointer = max(1, reference_record_pointer - 1);

						shared_lock<std::shared_mutex> LockStrokeBackImageSm(StrokeBackImageSm);
						shared_lock<std::shared_mutex> LockExtremePointSm(ExtremePointSm);
						RecallImage.push_back({ drawpad, extreme_point, 0 });
						RecallImagePeak = max((int)RecallImage.size(), RecallImagePeak);
						LockExtremePointSm.unlock();
						LockStrokeBackImageSm.unlock();
					}
					if (FirstDraw) RecallImageManipulated = std::chrono::high_resolution_clock::now();
					FirstDraw = false;

					unique_lock<shared_mutex> lock2(touchTempSm);
					TouchTemp.pop_front();
					lock2.unlock();

					thread MultiFingerDrawing_thread(MultiFingerDrawing, touchPoint.pid, touchPoint.mode, stateMode, nextPointMode);
					MultiFingerDrawing_thread.detach();
				}
				else break;
			}

			this_thread::sleep_for(chrono::milliseconds(10));
		}
	}

	int i = 1;
	for (; i <= 10; i++)
	{
		using namespace AnyThingDraw::Thread;

		if (!GetStatus("DrawpadDrawing")) break;
		this_thread::sleep_for(chrono::milliseconds(500));
	}

	return 0;
}