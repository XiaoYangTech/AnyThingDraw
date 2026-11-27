#pragma once

#include "ATDrawMain.h"

enum class StateModeSelectEnum
{
	ATDrawSelection,
	ATDrawPen,
	ATDrawEraser,
	ATDrawShape,

	ATDrawTouchTest
};
enum class PenModeSelectEnum
{
	ATDrawPenBrush1,
	ATDrawPenHighlighter1
};
enum class ShapeModeSelectEnum
{
	ATDrawShapeStraightLine1,
	ATDrawShapeDashedLine1,
	ATDrawShapeTriangle1,
	ATDrawShapeRectangle1,
	ATDrawShapeCircle1
};

// 当前情况下 直线 和 矩形 绘制的样式跟随画笔

class StateModeClass
{
public:
	StateModeClass()
	{
		StateModeSelect = StateModeSelectEnum::ATDrawSelection;
		StateModeSelectTarget = StateModeSelectEnum::ATDrawSelection;
		StateModeSelectEcho = StateModeSelectEnum::ATDrawSelection;

		{
			Pen.ModeSelect = PenModeSelectEnum::ATDrawPenBrush1;
			Pen.Brush1.width = Pen.Brush1.widthPreset = 3;
			Pen.Brush1.color = RGBA(255, 16, 0, 255);
			Pen.Highlighter1.width = Pen.Highlighter1.widthPreset = 35;
			Pen.Highlighter1.color = RGBA(255, 30, 207, 255); // TODO 后续添加透明度选项
		}
		{
			Shape.ModeSelect = ShapeModeSelectEnum::ATDrawShapeStraightLine1;
			Shape.StraightLine1.width = 3;
			Shape.StraightLine1.color = RGBA(255, 16, 0, 255);
			Shape.Rectangle1.width = 3;
			Shape.Rectangle1.color = RGBA(255, 16, 0, 255);
		}
	}

public:
	StateModeSelectEnum StateModeSelect;
	StateModeSelectEnum StateModeSelectTarget;
	StateModeSelectEnum StateModeSelectEcho;

	struct
	{
		PenModeSelectEnum ModeSelect;

		struct
		{
			float width;
			COLORREF color;

			float widthPreset;
		}Brush1;
		struct
		{
			float width;
			COLORREF color;

			float widthPreset;
		}Highlighter1;
	}Pen;
	struct
	{
		ShapeModeSelectEnum ModeSelect;

		struct
		{
			float width;
			COLORREF color;
		}StraightLine1;
		struct
		{
			float width;
			COLORREF color;
		}Rectangle1;
	}Shape;
};
extern StateModeClass stateMode;

bool SetPenWidth(float targetWidth, bool setMemory = true);
bool SetPenColor(COLORREF targetColor, bool setMemory = true);

// 每日刷新：每天 0 点把画笔恢复为红色 + 用户设定粗细，防止画笔被随意修改
void ApplyDailyRefreshDefaults();
void CheckDailyRefresh();
void DailyRefreshTick();
bool ChangeStateModeToSelection();

// 橡皮清空回批注的过渡期间：UI 继续按橡皮显示，避免短暂闪现“选择”状态
extern bool eraserClearInProgress;
StateModeSelectEnum GetDisplayModeForUi();
bool ChangeStateModeToPen();
bool ChangeStateModeToShape();
bool ChangeStateModeToEraser();
bool ChangeStateModeToTouchTest();

void StateMonitoring();

struct StateModeStruct_Discard
{
	float brushWidth;
	COLORREF brushColor;

	float brushMode;
	/* 过时设定，后续抛弃
	* 1 画笔
	* 2 荧光笔
	* 3 直线
	* 4 矩形
	*/
};
bool GetStateMode_Discard(StateModeStruct_Discard* stateModeInfo);
