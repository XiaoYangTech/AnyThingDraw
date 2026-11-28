#pragma once
#include "ATDrawMain.h"

extern bool FirstDraw;

class StrokeImageClass
{
public:
	StrokeImageClass()
	{
		canvas = nullptr;
		endMode = 0;
		alpha = 255;
	}
	~StrokeImageClass()
	{
		if (canvas != nullptr)
		{
			delete canvas;
			canvas = nullptr;
		}
	}

public:
	shared_mutex sm;
	IMAGE* canvas;
	int endMode; // 1 绘制到画布上 2 不绘制到画布上
	int alpha;
};

extern shared_mutex StrokeImageListSm;
extern vector<StrokeImageClass*> StrokeImageList;

extern shared_mutex StrokeBackImageSm;

extern bool drawWaiting;
extern shared_mutex drawWaitingSm;

extern IMAGE drawpad;
extern IMAGE window_background;
void ATRDrawCanvasClear();

extern HHOOK DrawpadHookCall;
LRESULT CALLBACK DrawpadHookCallback(int nCode, WPARAM wParam, LPARAM lParam);
void DrawpadInstallHook();

// 快捷键捕获（供设置界面使用）：action 0..5 = 定格/穿透/撤销/结束放映/上一页/下一页，-1 空闲
extern ATDrawAtomic<int> shortcutCaptureAction;
extern ATDrawAtomic<unsigned> shortcutCaptureVk;   // 捕获到的 vk；0xFFFFFFFF 表示取消
extern ATDrawAtomic<unsigned> shortcutCaptureMods; // bit0 ctrl bit1 shift bit2 alt bit3 win
extern ATDrawAtomic<unsigned> shortcutCaptureSession; // 每次开始捕获自增，用于重置钩子超时状态

void ResetPrepareCanvas();
int drawpad_main();