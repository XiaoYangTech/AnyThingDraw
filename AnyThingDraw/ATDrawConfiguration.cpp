#include "ATDrawConfiguration.h"

#include "ATDrawText.h"
#include "ATDrawState.h"

// 占用文件
bool OccupyFileForRead(HANDLE* hFile, const wstring& filePath)
{
	if (!filesystem::exists(filePath)) return false;

	for (int time = 1; time <= 5; time++)
	{
		*hFile = CreateFileW(
			filePath.c_str(),
			GENERIC_READ,
			0,              // 不共享，独占访问
			NULL,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			NULL
		);

		if (*hFile != INVALID_HANDLE_VALUE) break;
		else if (time >= 3) return false;

		this_thread::sleep_for(chrono::milliseconds(100));
	}

	if (*hFile != INVALID_HANDLE_VALUE) return true;
	return false;
}
bool OccupyFileForWrite(HANDLE* hFile, const wstring& filePath)
{
	filesystem::path directoryPath = filesystem::path(filePath).parent_path();
	if (!filesystem::exists(directoryPath)) {
		error_code ec;
		filesystem::create_directories(directoryPath, ec);
	}

	for (int time = 1; time <= 5; time++)
	{
		*hFile = CreateFileW(
			filePath.c_str(),
			GENERIC_READ | GENERIC_WRITE,
			0,              // 不共享，独占访问
			NULL,
			OPEN_ALWAYS,
			FILE_ATTRIBUTE_NORMAL,
			NULL
		);

		if (*hFile != INVALID_HANDLE_VALUE) break;
		else if (time >= 3) return false;

		this_thread::sleep_for(chrono::milliseconds(100));
	}

	if (*hFile != INVALID_HANDLE_VALUE) return true;
	return false;
}
// 释放文件
bool UnOccupyFile(HANDLE* hFile)
{
	if (*hFile != NULL && *hFile != INVALID_HANDLE_VALUE)
	{
		CloseHandle(*hFile);
		return true;
	}
	return false;
}

SetListStruct setlist;
shared_mutex setlistUpdateMutex;
Json::Value setlistVal;
// settings.json 的读改写必须串行：ReadSetting / WriteSetting / PptCom* / GetMemory / SetMemory
// 会分别被设置页、画笔线程、PPT 联动线程调用，并发读写会互相踩踏（写入失败后静默丢设置）
static mutex settingsFileMutex;
static bool unifiedRootLoadFailed = false;	// 旧配置存在但读不出来：本次写入必须放弃，避免把整份配置覆盖成空
// 统一设置文件：deploy / pptcom / memory 合并到 userDataPath\settings.json
// 统一设置文件根对象：启动后只在第一次写入前加载一次，之后所有写函数都基于同一份内存对象合并，
// 避免"读取旧副本 -> 写回"把其它写函数的改动覆盖掉（PPT/白板/画笔记忆设置丢失的根因）。
// 注意：调用方必须已持有 settingsFileMutex，并且必须在打开写句柄之前调用本函数。
// 旧实现把本函数放在 OccupyFileForWrite 之后：首次启动时自己的独占写句柄会让这里读文件失败
//（ERROR_SHARING_VIOLATION），缓存被当成空对象，第一次 WriteSetting 就把 Draw.*（画笔粗细/颜色）
// 和 PPT 工具栏设置整组从 settings.json 抹掉——这是"画笔粗细不保存 / 每日刷新失效"的根因。
static Json::Value& UnifiedRoot()
{
	static bool loaded = false;
	static Json::Value cache;
	if (loaded) return cache;

	unifiedRootLoadFailed = false;
	const wstring settingsPath = userDataPath + L"settings.json";
	HANDLE h = CreateFileW(
		settingsPath.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		NULL,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		// 首次运行还没有配置文件：按空配置处理；其它错误保留 loaded=false，稍后重试
		const DWORD err = GetLastError();
		if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) loaded = true;
		else unifiedRootLoadFailed = true;
		return cache;
	}

	LARGE_INTEGER sz = {};
	if (!GetFileSizeEx(h, &sz))
	{
		UnOccupyFile(&h);
		unifiedRootLoadFailed = true;
		return cache;
	}
	if (sz.QuadPart <= 0)
	{
		UnOccupyFile(&h);
		loaded = true;
		return cache;
	}

	DWORD n = static_cast<DWORD>(sz.QuadPart);
	string s(n, '\0');
	DWORD read = 0;
	SetFilePointer(h, 0, NULL, FILE_BEGIN);
	bool ok = ReadFile(h, &s[0], n, &read, NULL) && read == n;
	UnOccupyFile(&h);
	if (!ok)
	{
		unifiedRootLoadFailed = true;
		return cache;
	}

	if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF) s = s.substr(3);
	Json::CharReaderBuilder rb;
	unique_ptr<Json::CharReader> reader(rb.newCharReader());
	string errs;
	Json::Value parsed;
	if (reader->parse(s.data(), s.data() + s.size(), &parsed, &errs) && parsed.isObject()) cache = parsed;
	loaded = true;	// 文件已成功读取（内容损坏也按空配置处理，避免每次写都反复重试）
	return cache;
}
static void MergeJsonValue(Json::Value& root, const Json::Value& add)
{
	for (const auto& k : add.getMemberNames())
	{
		if (add[k].isObject() && root[k].isObject()) MergeJsonValue(root[k], add[k]);
		else root[k] = add[k];
	}
}
bool ReadSetting()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	HANDLE fileHandle = NULL;
	if (!OccupyFileForRead(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	LARGE_INTEGER fileSize;
	if (!GetFileSizeEx(fileHandle, &fileSize))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	DWORD dwSize = static_cast<DWORD>(fileSize.QuadPart);
	string jsonContent = string(dwSize, '\0');

	DWORD bytesRead = 0;
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!ReadFile(fileHandle, &jsonContent[0], dwSize, &bytesRead, NULL) || bytesRead != dwSize)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	if (jsonContent.compare(0, 3, "\xEF\xBB\xBF") == 0) jsonContent = jsonContent.substr(3);
	UnOccupyFile(&fileHandle);

	istringstream jsonContentStream(jsonContent);
	Json::CharReaderBuilder readerBuilder;
	string jsonErr;

	if (Json::parseFromStream(readerBuilder, jsonContentStream, &setlistVal, &jsonErr))
	{
		if (setlistVal.isMember("ConfigurationSetting") && setlistVal["ConfigurationSetting"].isObject())
		{
			if (setlistVal["ConfigurationSetting"].isMember("Enable") && setlistVal["ConfigurationSetting"]["Enable"].isBool())
				setlist.configurationSetting.enable = setlistVal["ConfigurationSetting"]["Enable"].asBool();
		}

		if (setlistVal.isMember("StartUp") && setlistVal["StartUp"].isBool())
			setlist.startUp = setlistVal["StartUp"].asBool();

		if (setlistVal.isMember("BasicInfo") && setlistVal["BasicInfo"].isObject())
		{
			if (setlistVal["BasicInfo"].isMember("DeviceKey") && setlistVal["BasicInfo"]["DeviceKey"].isString())
				deviceKey = utf8ToUtf16(setlistVal["BasicInfo"]["DeviceKey"].asString());
		}
		if (setlistVal.isMember("SettingGlobalScale") && setlistVal["SettingGlobalScale"].isDouble())
			setlist.settingGlobalScale = setlistVal["SettingGlobalScale"].asDouble();


		if (setlistVal.isMember("TopSleepTime") && setlistVal["TopSleepTime"].isInt())
			setlist.topSleepTime = setlistVal["TopSleepTime"].asInt();
		if (setlistVal.isMember("RightClickClose") && setlistVal["RightClickClose"].isBool())
			setlist.RightClickClose = setlistVal["RightClickClose"].asBool();
		{
			if (setlistVal.isMember("BrushRecover") && setlistVal["BrushRecover"].isBool())
				setlist.BrushRecover = setlistVal["BrushRecover"].asBool();
			if (setlistVal.isMember("RubberRecover") && setlistVal["RubberRecover"].isBool())
				setlist.RubberRecover = setlistVal["RubberRecover"].asBool();
		}
		if (setlistVal.isMember("Regular") && setlistVal["Regular"].isObject())
		{
			{
				if (setlistVal["Regular"].isMember("MoveRecover") && setlistVal["Regular"]["MoveRecover"].isBool())
					setlist.regularSetting.moveRecover = setlistVal["Regular"]["MoveRecover"].asBool();
				if (setlistVal["Regular"].isMember("ClickRecover") && setlistVal["Regular"]["ClickRecover"].isBool())
					setlist.regularSetting.clickRecover = setlistVal["Regular"]["ClickRecover"].asBool();
			}

			if (setlistVal["Regular"].isMember("AvoidFullScreen") && setlistVal["Regular"]["AvoidFullScreen"].isBool())
				setlist.regularSetting.avoidFullScreen = setlistVal["Regular"]["AvoidFullScreen"].asBool();
			if (setlistVal["Regular"].isMember("TeachingSafetyMode") && setlistVal["Regular"]["TeachingSafetyMode"].isInt())
				setlist.regularSetting.teachingSafetyMode = setlistVal["Regular"]["TeachingSafetyMode"].asInt();
		}

		if (setlistVal.isMember("PaintDevice") && setlistVal["PaintDevice"].isInt())
			setlist.paintDevice = setlistVal["PaintDevice"].asInt();
		if (setlistVal.isMember("DisableRTS") && setlistVal["DisableRTS"].isBool())
			setlist.disableRTS = setlistVal["DisableRTS"].asBool();
		if (setlistVal.isMember("LiftStraighten") && setlistVal["LiftStraighten"].isBool())
			setlist.liftStraighten = setlistVal["LiftStraighten"].asBool();
		if (setlistVal.isMember("WaitStraighten") && setlistVal["WaitStraighten"].isBool())
			setlist.waitStraighten = setlistVal["WaitStraighten"].asBool();
		if (setlistVal.isMember("PointAdsorption") && setlistVal["PointAdsorption"].isBool())
			setlist.pointAdsorption = setlistVal["PointAdsorption"].asBool();
		if (setlistVal.isMember("SmoothWriting") && setlistVal["SmoothWriting"].isBool())
			setlist.smoothWriting = setlistVal["SmoothWriting"].asBool();
		if (setlistVal.isMember("EraserQuickClean") && setlistVal["EraserQuickClean"].isBool())
			setlist.eraserQuickClean = setlistVal["EraserQuickClean"].asBool();
		if (setlistVal.isMember("EraserSetting") && setlistVal["EraserSetting"].isObject())
		{
			if (setlistVal["EraserSetting"].isMember("EraserMode") && setlistVal["EraserSetting"]["EraserMode"].isInt())
				setlist.eraserSetting.eraserMode = setlistVal["EraserSetting"]["EraserMode"].asInt();
			if (setlistVal["EraserSetting"].isMember("EraserSize") && setlistVal["EraserSetting"]["EraserSize"].isInt())
				setlist.eraserSetting.eraserSize = setlistVal["EraserSetting"]["EraserSize"].asInt();
		}
		if (setlistVal.isMember("HideTouchPointerBeta") && setlistVal["HideTouchPointerBeta"].isBool())
			setlist.hideTouchPointer = setlistVal["HideTouchPointerBeta"].asBool();

		if (setlistVal.isMember("Save") && setlistVal["Save"].isObject())
		{
			if (setlistVal["Save"].isMember("Enable") && setlistVal["Save"]["Enable"].isBool())
				setlist.saveSetting.enable = setlistVal["Save"]["Enable"].asBool();
			if (setlistVal["Save"].isMember("SaveDays") && setlistVal["Save"]["SaveDays"].isInt())
				setlist.saveSetting.saveDays = setlistVal["Save"]["SaveDays"].asInt();
		}
		if (setlistVal.isMember("Performance") && setlistVal["Performance"].isObject())
		{
			if (setlistVal["Performance"].isMember("PreparationQuantity") && setlistVal["Performance"]["PreparationQuantity"].isInt())
				setlist.performanceSetting.preparationQuantity = setlistVal["Performance"]["PreparationQuantity"].asInt();

			if (setlistVal["Performance"].isMember("SuperDrawBeta2") && setlistVal["Performance"]["SuperDrawBeta2"].isBool())
				setlist.performanceSetting.superDraw = setlistVal["Performance"]["SuperDrawBeta2"].asBool();
			if (setlistVal["Performance"].isMember("SuperDrawAutoV1") && setlistVal["Performance"]["SuperDrawAutoV1"].isBool())
				setlist.performanceSetting.superDrawAutoConfigured = setlistVal["Performance"]["SuperDrawAutoV1"].asBool();
		}
		if (setlistVal.isMember("Preset") && setlistVal["Preset"].isObject())
		{
			if (setlistVal["Preset"].isMember("MemoryWidth") && setlistVal["Preset"]["MemoryWidth"].isBool())
				setlist.presetSetting.memoryWidth = setlistVal["Preset"]["MemoryWidth"].asBool();
			if (setlistVal["Preset"].isMember("MemoryColor") && setlistVal["Preset"]["MemoryColor"].isBool())
				setlist.presetSetting.memoryColor = setlistVal["Preset"]["MemoryColor"].asBool();

			if (setlistVal["Preset"].isMember("AutoDefaultWidth") && setlistVal["Preset"]["AutoDefaultWidth"].isBool())
				setlist.presetSetting.autoDefaultWidth = setlistVal["Preset"]["AutoDefaultWidth"].asBool();
			if (setlistVal["Preset"].isMember("DefaultBrush1Width") && setlistVal["Preset"]["DefaultBrush1Width"].isDouble())
				setlist.presetSetting.defaultBrush1Width = static_cast<float>(setlistVal["Preset"]["DefaultBrush1Width"].asDouble());
			if (setlistVal["Preset"].isMember("DefaultHighlighter1Width") && setlistVal["Preset"]["DefaultHighlighter1Width"].isDouble())
				setlist.presetSetting.defaultHighlighter1Width = static_cast<float>(setlistVal["Preset"]["DefaultHighlighter1Width"].asDouble());

			if (setlistVal["Preset"].isMember("DailyRefreshEnable") && setlistVal["Preset"]["DailyRefreshEnable"].isBool())
				setlist.presetSetting.dailyRefreshEnable = setlistVal["Preset"]["DailyRefreshEnable"].asBool();
			if (setlistVal["Preset"].isMember("DailyRefreshBrushWidth") && setlistVal["Preset"]["DailyRefreshBrushWidth"].isDouble())
				setlist.presetSetting.dailyRefreshBrushWidth = static_cast<float>(setlistVal["Preset"]["DailyRefreshBrushWidth"].asDouble());
				if (setlist.presetSetting.dailyRefreshBrushWidth <= 0.0f) setlist.presetSetting.dailyRefreshBrushWidth = 8.0f;
				if (setlist.presetSetting.dailyRefreshBrushWidth == 5.0f) setlist.presetSetting.dailyRefreshBrushWidth = 8.0f;
			if (setlistVal["Preset"].isMember("DailyRefreshLastDate") && setlistVal["Preset"]["DailyRefreshLastDate"].isString())
				setlist.presetSetting.dailyRefreshLastDate = utf8ToUtf16(setlistVal["Preset"]["DailyRefreshLastDate"].asString());
		}

		if (setlistVal.isMember("UpdateSetting") && setlistVal["UpdateSetting"].isObject())
		{
			{
				unique_lock<shared_mutex> lock(setlistUpdateMutex);
				if (setlistVal["UpdateSetting"].isMember("EnableAutoUpdate") && setlistVal["UpdateSetting"]["EnableAutoUpdate"].isBool())
					setlist.enableAutoUpdate = setlistVal["UpdateSetting"]["EnableAutoUpdate"].asBool();
				if (setlistVal["UpdateSetting"].isMember("UpdateArchitecture") && setlistVal["UpdateSetting"]["UpdateArchitecture"].isString())
				{
					setlist.updateArchitecture = setlistVal["UpdateSetting"]["UpdateArchitecture"].asString();
					if (setlist.updateArchitecture != "win32" && setlist.updateArchitecture != "win64" && setlist.updateArchitecture != "arm64")
						setlist.updateArchitecture = "win32";
				}
			}
		}

		if (setlistVal.isMember("PlugIn") && setlistVal["PlugIn"].isObject())
		{
			if (setlistVal["PlugIn"].isMember("DesktopDrawpadBlocker") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"].isObject())
			{
				if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"].isMember("Enable") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Enable"].isBool())
					ddbInteractionSetList.enable = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Enable"].asBool();
				if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"].isMember("RunAsAdmin") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["RunAsAdmin"].isBool())
					ddbInteractionSetList.runAsAdmin = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["RunAsAdmin"].asBool();
				if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"].isMember("SleepTime") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["SleepTime"].isInt())
					ddbInteractionSetList.sleepTime = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["SleepTime"].asInt();

				if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"].isMember("Intercept") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isObject())
				{
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoWhiteboard3Floating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard3Floating"].isBool())
						ddbInteractionSetList.intercept.SeewoWhiteboard3Floating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard3Floating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoWhiteboard5Floating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard5Floating"].isBool())
						ddbInteractionSetList.intercept.SeewoWhiteboard5Floating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard5Floating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoWhiteboard5CFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard5CFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoWhiteboard5CFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard5CFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoPincoSideBarFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPincoSideBarFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoPincoSideBarFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPincoSideBarFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoPincoDrawingFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPincoDrawingFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoPincoDrawingFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPincoDrawingFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoPPTFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPPTFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoPPTFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPPTFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoIwbAssistantFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoIwbAssistantFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoIwbAssistantFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoIwbAssistantFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("YiouBoardFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["YiouBoardFloating"].isBool())
						ddbInteractionSetList.intercept.YiouBoardFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["YiouBoardFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("AiClassFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["AiClassFloating"].isBool())
						ddbInteractionSetList.intercept.AiClassFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["AiClassFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("ClassInXFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ClassInXFloating"].isBool())
						ddbInteractionSetList.intercept.ClassInXFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ClassInXFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("IntelligentClassFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["IntelligentClassFloating"].isBool())
						ddbInteractionSetList.intercept.IntelligentClassFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["IntelligentClassFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("ChangYanFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ChangYanFloating"].isBool())
						ddbInteractionSetList.intercept.ChangYanFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ChangYanFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("ChangYan5Floating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ChangYan5Floating"].isBool())
						ddbInteractionSetList.intercept.ChangYan5Floating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ChangYan5Floating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("Iclass30SidebarFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["Iclass30SidebarFloating"].isBool())
						ddbInteractionSetList.intercept.Iclass30SidebarFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["Iclass30SidebarFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("Iclass30Floating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["Iclass30Floating"].isBool())
						ddbInteractionSetList.intercept.Iclass30Floating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["Iclass30Floating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoDesktopSideBarFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoDesktopSideBarFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoDesktopSideBarFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoDesktopSideBarFloating"].asBool();
					if (setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"].isMember("SeewoDesktopDrawingFloating") && setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoDesktopDrawingFloating"].isBool())
						ddbInteractionSetList.intercept.SeewoDesktopDrawingFloating = setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoDesktopDrawingFloating"].asBool();
				}
			}

		}
		if (setlistVal.isMember("Component") && setlistVal["Component"].isObject())
		{
			// shortcutButton
			if (setlistVal["Component"].isMember("ShortcutButton") && setlistVal["Component"]["ShortcutButton"].isObject())
			{
				// appliance
				if (setlistVal["Component"]["ShortcutButton"].isMember("Appliance") && setlistVal["Component"]["ShortcutButton"]["Appliance"].isObject())
				{
					if (setlistVal["Component"]["ShortcutButton"]["Appliance"].isMember("Explorer") && setlistVal["Component"]["ShortcutButton"]["Appliance"]["Explorer"].isBool())
						setlist.component.shortcutButton.appliance.explorer = setlistVal["Component"]["ShortcutButton"]["Appliance"]["Explorer"].asBool();
					if (setlistVal["Component"]["ShortcutButton"]["Appliance"].isMember("Taskmgr") && setlistVal["Component"]["ShortcutButton"]["Appliance"]["Taskmgr"].isBool())
						setlist.component.shortcutButton.appliance.taskmgr = setlistVal["Component"]["ShortcutButton"]["Appliance"]["Taskmgr"].asBool();
					if (setlistVal["Component"]["ShortcutButton"]["Appliance"].isMember("Control") && setlistVal["Component"]["ShortcutButton"]["Appliance"]["Control"].isBool())
						setlist.component.shortcutButton.appliance.control = setlistVal["Component"]["ShortcutButton"]["Appliance"]["Control"].asBool();
				}
				// system
				if (setlistVal["Component"]["ShortcutButton"].isMember("System") && setlistVal["Component"]["ShortcutButton"]["System"].isObject())
				{
					if (setlistVal["Component"]["ShortcutButton"]["System"].isMember("Desktop") && setlistVal["Component"]["ShortcutButton"]["System"]["Desktop"].isBool())
						setlist.component.shortcutButton.system.desktop = setlistVal["Component"]["ShortcutButton"]["System"]["Desktop"].asBool();
					if (setlistVal["Component"]["ShortcutButton"]["System"].isMember("LockWorkStation") && setlistVal["Component"]["ShortcutButton"]["System"]["LockWorkStation"].isBool())
						setlist.component.shortcutButton.system.lockWorkStation = setlistVal["Component"]["ShortcutButton"]["System"]["LockWorkStation"].asBool();
				}
				// keyboard
				if (setlistVal["Component"]["ShortcutButton"].isMember("Keyboard") && setlistVal["Component"]["ShortcutButton"]["Keyboard"].isObject())
				{
					if (setlistVal["Component"]["ShortcutButton"]["Keyboard"].isMember("Keyboardesc") && setlistVal["Component"]["ShortcutButton"]["Keyboard"]["Keyboardesc"].isBool())
						setlist.component.shortcutButton.keyboard.keyboardesc = setlistVal["Component"]["ShortcutButton"]["Keyboard"]["Keyboardesc"].asBool();
					if (setlistVal["Component"]["ShortcutButton"]["Keyboard"].isMember("KeyboardAltF4") && setlistVal["Component"]["ShortcutButton"]["Keyboard"]["KeyboardAltF4"].isBool())
						setlist.component.shortcutButton.keyboard.keyboardAltF4 = setlistVal["Component"]["ShortcutButton"]["Keyboard"]["KeyboardAltF4"].asBool();
				}
			}
		}

		// 快捷键（每个动作一个对象，含 Slots 数组，每项 Vk/Ctrl/Shift/Alt/Win；缺省字段保持默认值）
		if (setlistVal.isMember("Shortcut") && setlistVal["Shortcut"].isObject())
		{
			auto readShortcut = [](const char* name, auto& binding)
			{
				if (!setlistVal["Shortcut"].isMember(name)) return;

				const Json::Value& actionVal = setlistVal["Shortcut"][name];
				if (!actionVal.isObject() || !actionVal.isMember("Slots") || !actionVal["Slots"].isArray()) return;

				const Json::Value& slots = actionVal["Slots"];
				for (int i = 0; i < 3 && i < static_cast<int>(slots.size()); ++i)
				{
					const Json::Value& slot = slots[i];
					if (!slot.isObject()) continue;

					if (slot.isMember("Vk") && slot["Vk"].isInt()) binding.vk[i] = slot["Vk"].asInt();
					if (slot.isMember("Ctrl") && slot["Ctrl"].isBool()) binding.ctrl[i] = slot["Ctrl"].asBool();
					if (slot.isMember("Shift") && slot["Shift"].isBool()) binding.shift[i] = slot["Shift"].asBool();
					if (slot.isMember("Alt") && slot["Alt"].isBool()) binding.alt[i] = slot["Alt"].asBool();
					if (slot.isMember("Win") && slot["Win"].isBool()) binding.win[i] = slot["Win"].asBool();
				}
			};

			readShortcut("Freeze", setlist.shortcut.freeze);
			readShortcut("Penetrate", setlist.shortcut.penetrate);
			readShortcut("ToggleMode", setlist.shortcut.toggleMode);
			readShortcut("Recall", setlist.shortcut.recall);
			readShortcut("EndShow", setlist.shortcut.endShow);
			readShortcut("PreviousPage", setlist.shortcut.previousPage);
			readShortcut("NextPage", setlist.shortcut.nextPage);
		}

	}
	else return false;

	return true;
}
bool WriteSetting()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	// 必须在打开写句柄之前加载旧配置，否则首次写入会读不到旧文件而把其它分组抹掉
	Json::Value& unifiedRoot = UnifiedRoot();
	if (unifiedRootLoadFailed) return false;

	// 始终重建输出补丁：避免把启动时读入的旧快照整块合并回去，覆盖其它写函数（如 PPT 配置）的改动
	setlistVal.clear();
	bool enableAutoUpdate;
	string updateArchitecture;
	{
		shared_lock<shared_mutex> lock(setlistUpdateMutex);
		enableAutoUpdate = setlist.enableAutoUpdate;
		updateArchitecture = setlist.updateArchitecture;
	}
	{
		{
			setlistVal["ConfigurationSetting"]["Enable"] = Json::Value(setlist.configurationSetting.enable);
		}

		setlistVal["StartUp"] = Json::Value(setlist.startUp);
		setlistVal["SettingGlobalScale"] = Json::Value(setlist.settingGlobalScale);

		setlistVal["TopSleepTime"] = Json::Value(setlist.topSleepTime);
		setlistVal["RightClickClose"] = Json::Value(setlist.RightClickClose);
		{
			setlistVal["BrushRecover"] = Json::Value(setlist.BrushRecover);
			setlistVal["RubberRecover"] = Json::Value(setlist.RubberRecover);
		}
		{
			setlistVal["Regular"]["MoveRecover"] = Json::Value(setlist.regularSetting.moveRecover);
			setlistVal["Regular"]["ClickRecover"] = Json::Value(setlist.regularSetting.clickRecover);
		}
		setlistVal["Regular"]["AvoidFullScreen"] = Json::Value(setlist.regularSetting.avoidFullScreen);
		setlistVal["Regular"]["TeachingSafetyMode"] = Json::Value(setlist.regularSetting.teachingSafetyMode);

		setlistVal["PaintDevice"] = Json::Value(setlist.paintDevice);
		setlistVal["DisableRTS"] = Json::Value(setlist.disableRTS);
		setlistVal["LiftStraighten"] = Json::Value(setlist.liftStraighten);
		setlistVal["WaitStraighten"] = Json::Value(setlist.waitStraighten);
		setlistVal["PointAdsorption"] = Json::Value(setlist.pointAdsorption);
		setlistVal["SmoothWriting"] = Json::Value(setlist.smoothWriting);
	setlistVal["EraserQuickClean"] = Json::Value(setlist.eraserQuickClean);
		{
			setlistVal["EraserSetting"]["EraserMode"] = Json::Value(setlist.eraserSetting.eraserMode);
			setlistVal["EraserSetting"]["EraserSize"] = Json::Value(setlist.eraserSetting.eraserSize);
		}
		setlistVal["HideTouchPointerBeta"] = Json::Value(setlist.hideTouchPointer);

		{
			setlistVal["Save"]["Enable"] = Json::Value(setlist.saveSetting.enable);
			setlistVal["Save"]["SaveDays"] = Json::Value(setlist.saveSetting.saveDays);
		}
		{
			setlistVal["Performance"]["PreparationQuantity"] = Json::Value(setlist.performanceSetting.preparationQuantity);

			setlistVal["Performance"]["SuperDrawBeta2"] = Json::Value(setlist.performanceSetting.superDraw);
			setlistVal["Performance"]["SuperDrawAutoV1"] = Json::Value(setlist.performanceSetting.superDrawAutoConfigured);
		}
		{
			setlistVal["Preset"]["MemoryWidth"] = Json::Value(setlist.presetSetting.memoryWidth);
			setlistVal["Preset"]["MemoryColor"] = Json::Value(setlist.presetSetting.memoryColor);

			setlistVal["Preset"]["AutoDefaultWidth"] = Json::Value(setlist.presetSetting.autoDefaultWidth);
			setlistVal["Preset"]["DefaultBrush1Width"] = Json::Value(static_cast<double>(setlist.presetSetting.defaultBrush1Width));
			setlistVal["Preset"]["DefaultHighlighter1Width"] = Json::Value(static_cast<double>(setlist.presetSetting.defaultHighlighter1Width));

			setlistVal["Preset"]["DailyRefreshEnable"] = Json::Value(setlist.presetSetting.dailyRefreshEnable);
			setlistVal["Preset"]["DailyRefreshBrushWidth"] = Json::Value(static_cast<double>(setlist.presetSetting.dailyRefreshBrushWidth));
			setlistVal["Preset"]["DailyRefreshLastDate"] = Json::Value(utf16ToUtf8(setlist.presetSetting.dailyRefreshLastDate));
		}

		{
			setlistVal["UpdateSetting"]["EnableAutoUpdate"] = Json::Value(enableAutoUpdate);
			setlistVal["UpdateSetting"]["UpdateArchitecture"] = Json::Value(updateArchitecture);
		}
		{
			setlistVal["BasicInfo"]["UserID"] = Json::Value(utf16ToUtf8(userId));
			setlistVal["BasicInfo"]["DeviceKey"] = Json::Value(utf16ToUtf8(deviceKey));
			setlistVal["BasicInfo"]["Edition"] = Json::Value(utf16ToUtf8(editionDate));
		}

		{
			{
				setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Enable"] = Json::Value(ddbInteractionSetList.enable);
				setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["RunAsAdmin"] = Json::Value(ddbInteractionSetList.runAsAdmin);
				setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["SleepTime"] = Json::Value(ddbInteractionSetList.sleepTime);

				{
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard3Floating"] = Json::Value(ddbInteractionSetList.intercept.SeewoWhiteboard3Floating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard5Floating"] = Json::Value(ddbInteractionSetList.intercept.SeewoWhiteboard5Floating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoWhiteboard5CFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoWhiteboard5CFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPincoSideBarFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoPincoSideBarFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPincoDrawingFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoPincoDrawingFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoPPTFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoPPTFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoIwbAssistantFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoIwbAssistantFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["YiouBoardFloating"] = Json::Value(ddbInteractionSetList.intercept.YiouBoardFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["AiClassFloating"] = Json::Value(ddbInteractionSetList.intercept.AiClassFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ClassInXFloating"] = Json::Value(ddbInteractionSetList.intercept.ClassInXFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["IntelligentClassFloating"] = Json::Value(ddbInteractionSetList.intercept.IntelligentClassFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ChangYanFloating"] = Json::Value(ddbInteractionSetList.intercept.ChangYanFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["ChangYan5Floating"] = Json::Value(ddbInteractionSetList.intercept.ChangYan5Floating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["Iclass30SidebarFloating"] = Json::Value(ddbInteractionSetList.intercept.Iclass30SidebarFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["Iclass30Floating"] = Json::Value(ddbInteractionSetList.intercept.Iclass30Floating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoDesktopSideBarFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoDesktopSideBarFloating);
					setlistVal["PlugIn"]["DesktopDrawpadBlocker"]["Intercept"]["SeewoDesktopDrawingFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoDesktopDrawingFloating);
				}
			}
			{
			}

			{
			}
		}
		{
			// shortcutButton
			{
				// appliance
				{
					setlistVal["Component"]["ShortcutButton"]["Appliance"]["Explorer"] = Json::Value(setlist.component.shortcutButton.appliance.explorer);
					setlistVal["Component"]["ShortcutButton"]["Appliance"]["Taskmgr"] = Json::Value(setlist.component.shortcutButton.appliance.taskmgr);
					setlistVal["Component"]["ShortcutButton"]["Appliance"]["Control"] = Json::Value(setlist.component.shortcutButton.appliance.control);
				}
				// system
				{
					setlistVal["Component"]["ShortcutButton"]["System"]["Desktop"] = Json::Value(setlist.component.shortcutButton.system.desktop);
					setlistVal["Component"]["ShortcutButton"]["System"]["LockWorkStation"] = Json::Value(setlist.component.shortcutButton.system.lockWorkStation);
				}
				// keyboard
				{
					setlistVal["Component"]["ShortcutButton"]["Keyboard"]["Keyboardesc"] = Json::Value(setlist.component.shortcutButton.keyboard.keyboardesc);
					setlistVal["Component"]["ShortcutButton"]["Keyboard"]["KeyboardAltF4"] = Json::Value(setlist.component.shortcutButton.keyboard.keyboardAltF4);
				}
			}
		}

		// 快捷键（每个动作一个对象，含 Slots 数组，每项 Vk/Ctrl/Shift/Alt/Win）
		{
			auto writeShortcut = [](const char* name, const auto& binding)
			{
				Json::Value slots(Json::arrayValue);
				for (int i = 0; i < 3; ++i)
				{
					Json::Value slot;
					slot["Vk"] = Json::Value(binding.vk[i].load());
					slot["Ctrl"] = Json::Value(binding.ctrl[i].load());
					slot["Shift"] = Json::Value(binding.shift[i].load());
					slot["Alt"] = Json::Value(binding.alt[i].load());
					slot["Win"] = Json::Value(binding.win[i].load());
					slots.append(slot);
				}

				setlistVal["Shortcut"][name]["Slots"] = slots;
			};

			writeShortcut("Freeze", setlist.shortcut.freeze);
			writeShortcut("Penetrate", setlist.shortcut.penetrate);
			writeShortcut("ToggleMode", setlist.shortcut.toggleMode);
			writeShortcut("Recall", setlist.shortcut.recall);
			writeShortcut("EndShow", setlist.shortcut.endShow);
			writeShortcut("PreviousPage", setlist.shortcut.previousPage);
			writeShortcut("NextPage", setlist.shortcut.nextPage);
		}

	}

	HANDLE fileHandle = NULL;
	if (!OccupyFileForWrite(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!SetEndOfFile(fileHandle))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	Json::StreamWriterBuilder writerBuilder;
	MergeJsonValue(unifiedRoot, setlistVal);
	string jsonContent = "\xEF\xBB\xBF" + Json::writeString(writerBuilder, unifiedRoot);

	DWORD bytesWritten = 0;
	if (!WriteFile(fileHandle, jsonContent.data(), static_cast<DWORD>(jsonContent.size()), &bytesWritten, NULL) || bytesWritten != jsonContent.size())
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	UnOccupyFile(&fileHandle);
	return true;
}

PptComSetListStruct pptComSetlist;
bool PptComReadSetting()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	HANDLE fileHandle = NULL;
	if (!OccupyFileForRead(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	LARGE_INTEGER fileSize;
	if (!GetFileSizeEx(fileHandle, &fileSize))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	DWORD dwSize = static_cast<DWORD>(fileSize.QuadPart);
	string jsonContent = string(dwSize, '\0');

	DWORD bytesRead = 0;
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!ReadFile(fileHandle, &jsonContent[0], dwSize, &bytesRead, NULL) || bytesRead != dwSize)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	if (jsonContent.compare(0, 3, "\xEF\xBB\xBF") == 0) jsonContent = jsonContent.substr(3);
	UnOccupyFile(&fileHandle);

	istringstream jsonContentStream(jsonContent);
	Json::CharReaderBuilder readerBuilder;
	Json::Value updateVal;
	string jsonErr;

	if (Json::parseFromStream(readerBuilder, jsonContentStream, &updateVal, &jsonErr))
	{
		if (updateVal.isMember("FixedHandWriting") && updateVal["FixedHandWriting"].isBool())
			pptComSetlist.fixedHandWriting = updateVal["FixedHandWriting"].asBool();
		if (updateVal.isMember("MemoryWidgetPosition") && updateVal["MemoryWidgetPosition"].isBool())
			pptComSetlist.memoryWidgetPosition = updateVal["MemoryWidgetPosition"].asBool();
		if (updateVal.isMember("MiddlePageNumOpenOutline") && updateVal["MiddlePageNumOpenOutline"].isBool())
			pptComSetlist.middlePageNumOpenOutline = updateVal["MiddlePageNumOpenOutline"].asBool();
		if (updateVal.isMember("ExitShowOnFocusLost") && updateVal["ExitShowOnFocusLost"].isBool())
			pptComSetlist.exitShowOnFocusLost = updateVal["ExitShowOnFocusLost"].asBool();
		if (updateVal.isMember("AllowWidgetDrag") && updateVal["AllowWidgetDrag"].isBool())
			pptComSetlist.allowWidgetDrag = updateVal["AllowWidgetDrag"].asBool();

		if (updateVal.isMember("ShowBottomBoth") && updateVal["ShowBottomBoth"].isBool())
			pptComSetlist.showBottomBoth = updateVal["ShowBottomBoth"].asBool();
		if (updateVal.isMember("ShowMiddleBoth") && updateVal["ShowMiddleBoth"].isBool())
			pptComSetlist.showMiddleBoth = updateVal["ShowMiddleBoth"].asBool();
		if (updateVal.isMember("ShowBottomMiddle") && updateVal["ShowBottomMiddle"].isBool())
			pptComSetlist.showBottomMiddle = updateVal["ShowBottomMiddle"].asBool();

		{
			if (updateVal.isMember("BottomBothWidth") && updateVal["BottomBothWidth"].isDouble())
				pptComSetlist.bottomBothWidth = (float)updateVal["BottomBothWidth"].asDouble();
			if (updateVal.isMember("BottomBothHeight") && updateVal["BottomBothHeight"].isDouble())
				pptComSetlist.bottomBothHeight = (float)updateVal["BottomBothHeight"].asDouble();
			if (updateVal.isMember("MiddleBothWidth") && updateVal["MiddleBothWidth"].isDouble())
				pptComSetlist.middleBothWidth = (float)updateVal["MiddleBothWidth"].asDouble();
			if (updateVal.isMember("MiddleBothHeight") && updateVal["MiddleBothHeight"].isDouble())
				pptComSetlist.middleBothHeight = (float)updateVal["MiddleBothHeight"].asDouble();
			if (updateVal.isMember("BottomMiddleWidth") && updateVal["BottomMiddleWidth"].isDouble())
				pptComSetlist.bottomMiddleWidth = (float)updateVal["BottomMiddleWidth"].asDouble();
			if (updateVal.isMember("BottomMiddleHeight") && updateVal["BottomMiddleHeight"].isDouble())
				pptComSetlist.bottomMiddleHeight = (float)updateVal["BottomMiddleHeight"].asDouble();
		}

		if (updateVal.isMember("BottomSideBothWidgetScale") && updateVal["BottomSideBothWidgetScale"].isDouble())
			pptComSetlist.bottomSideBothWidgetScale = (float)updateVal["BottomSideBothWidgetScale"].asDouble();
		if (updateVal.isMember("BottomSideMiddleWidgetScale") && updateVal["BottomSideMiddleWidgetScale"].isDouble())
			pptComSetlist.bottomSideMiddleWidgetScale = (float)updateVal["BottomSideMiddleWidgetScale"].asDouble();
		if (updateVal.isMember("MiddleSideBothWidgetScale") && updateVal["MiddleSideBothWidgetScale"].isDouble())
			pptComSetlist.middleSideBothWidgetScale = (float)updateVal["MiddleSideBothWidgetScale"].asDouble();

		// if (updateVal.isMember("AutoKillWpsProcess") && updateVal["AutoKillWpsProcess"].isBool())
		//		pptComSetlist.autoKillWpsProcess = updateVal["AutoKillWpsProcess"].asBool();
	}
	else return false;

	return true;
}
bool PptComReadSettingPositionOnly()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	HANDLE fileHandle = NULL;
	if (!OccupyFileForRead(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	LARGE_INTEGER fileSize;
	if (!GetFileSizeEx(fileHandle, &fileSize))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	DWORD dwSize = static_cast<DWORD>(fileSize.QuadPart);
	string jsonContent = string(dwSize, '\0');

	DWORD bytesRead = 0;
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!ReadFile(fileHandle, &jsonContent[0], dwSize, &bytesRead, NULL) || bytesRead != dwSize)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	if (jsonContent.compare(0, 3, "\xEF\xBB\xBF") == 0) jsonContent = jsonContent.substr(3);
	UnOccupyFile(&fileHandle);

	istringstream jsonContentStream(jsonContent);
	Json::CharReaderBuilder readerBuilder;
	Json::Value updateVal;
	string jsonErr;

	if (Json::parseFromStream(readerBuilder, jsonContentStream, &updateVal, &jsonErr))
	{
		if (updateVal.isMember("BottomBothWidth") && updateVal["BottomBothWidth"].isDouble())
			pptComSetlist.bottomBothWidth = (float)updateVal["BottomBothWidth"].asDouble();
		if (updateVal.isMember("BottomBothHeight") && updateVal["BottomBothHeight"].isDouble())
			pptComSetlist.bottomBothHeight = (float)updateVal["BottomBothHeight"].asDouble();
		if (updateVal.isMember("MiddleBothWidth") && updateVal["MiddleBothWidth"].isDouble())
			pptComSetlist.middleBothWidth = (float)updateVal["MiddleBothWidth"].asDouble();
		if (updateVal.isMember("MiddleBothHeight") && updateVal["MiddleBothHeight"].isDouble())
			pptComSetlist.middleBothHeight = (float)updateVal["MiddleBothHeight"].asDouble();
		if (updateVal.isMember("BottomMiddleWidth") && updateVal["BottomMiddleWidth"].isDouble())
			pptComSetlist.bottomMiddleWidth = (float)updateVal["BottomMiddleWidth"].asDouble();
		if (updateVal.isMember("BottomMiddleHeight") && updateVal["BottomMiddleHeight"].isDouble())
			pptComSetlist.bottomMiddleHeight = (float)updateVal["BottomMiddleHeight"].asDouble();
	}
	else return false;

	return true;
}
bool PptComWriteSetting()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	// 必须早于 OccupyFileForWrite：先读旧配置进缓存，再合并本次 PPT 设置
	Json::Value& unifiedRoot = UnifiedRoot();
	if (unifiedRootLoadFailed) return false;

	Json::Value updateVal;
	{
		updateVal["FixedHandWriting"] = Json::Value(pptComSetlist.fixedHandWriting);
		updateVal["MemoryWidgetPosition"] = Json::Value(pptComSetlist.memoryWidgetPosition);
		updateVal["MiddlePageNumOpenOutline"] = Json::Value(pptComSetlist.middlePageNumOpenOutline);
		updateVal["ExitShowOnFocusLost"] = Json::Value(pptComSetlist.exitShowOnFocusLost);
		updateVal["AllowWidgetDrag"] = Json::Value(pptComSetlist.allowWidgetDrag);

		updateVal["ShowBottomBoth"] = Json::Value(pptComSetlist.showBottomBoth);
		updateVal["ShowMiddleBoth"] = Json::Value(pptComSetlist.showMiddleBoth);
		updateVal["ShowBottomMiddle"] = Json::Value(pptComSetlist.showBottomMiddle);

		updateVal["BottomBothWidth"] = Json::Value(pptComSetlist.bottomBothWidth);
		updateVal["BottomBothHeight"] = Json::Value(pptComSetlist.bottomBothHeight);
		updateVal["MiddleBothWidth"] = Json::Value(pptComSetlist.middleBothWidth);
		updateVal["MiddleBothHeight"] = Json::Value(pptComSetlist.middleBothHeight);
		updateVal["BottomMiddleWidth"] = Json::Value(pptComSetlist.bottomMiddleWidth);
		updateVal["BottomMiddleHeight"] = Json::Value(pptComSetlist.bottomMiddleHeight);

		updateVal["BottomSideBothWidgetScale"] = Json::Value(pptComSetlist.bottomSideBothWidgetScale);
		updateVal["BottomSideMiddleWidgetScale"] = Json::Value(pptComSetlist.bottomSideMiddleWidgetScale);
		updateVal["MiddleSideBothWidgetScale"] = Json::Value(pptComSetlist.middleSideBothWidgetScale);

		// updateVal["AutoKillWpsProcess"] = Json::Value(pptComSetlist.autoKillWpsProcess);
	}

	HANDLE fileHandle = NULL;
	if (!OccupyFileForWrite(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!SetEndOfFile(fileHandle))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	Json::StreamWriterBuilder writerBuilder;
	MergeJsonValue(unifiedRoot, updateVal);
	string jsonContent = "\xEF\xBB\xBF" + Json::writeString(writerBuilder, unifiedRoot);

	DWORD bytesWritten = 0;
	if (!WriteFile(fileHandle, jsonContent.data(), static_cast<DWORD>(jsonContent.size()), &bytesWritten, NULL) || bytesWritten != jsonContent.size())
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	UnOccupyFile(&fileHandle);
	return true;
}

DdbInteractionSetListStruct ddbInteractionSetList;
bool DdbWriteInteraction(bool change, bool close)
{
	Json::Value updateVal;
	{
		updateVal["SleepTime"] = Json::Value(ddbInteractionSetList.sleepTime);

		updateVal["Mode"]["Mode"] = Json::Value(ddbInteractionSetList.mode);
		updateVal["Mode"]["HostPath"] = Json::Value(utf16ToUtf8(ddbInteractionSetList.hostPath));
		updateVal["Mode"]["RestartHost"] = Json::Value(ddbInteractionSetList.restartHost);

		{
			updateVal["Intercept"]["SeewoWhiteboard3Floating"] = Json::Value(ddbInteractionSetList.intercept.SeewoWhiteboard3Floating);
			updateVal["Intercept"]["SeewoWhiteboard5Floating"] = Json::Value(ddbInteractionSetList.intercept.SeewoWhiteboard5Floating);
			updateVal["Intercept"]["SeewoWhiteboard5CFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoWhiteboard5CFloating);
			updateVal["Intercept"]["SeewoPincoSideBarFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoPincoSideBarFloating);
			updateVal["Intercept"]["SeewoPincoDrawingFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoPincoDrawingFloating);
			updateVal["Intercept"]["SeewoPPTFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoPPTFloating);
			updateVal["Intercept"]["SeewoIwbAssistantFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoIwbAssistantFloating);
			updateVal["Intercept"]["YiouBoardFloating"] = Json::Value(ddbInteractionSetList.intercept.YiouBoardFloating);
			updateVal["Intercept"]["AiClassFloating"] = Json::Value(ddbInteractionSetList.intercept.AiClassFloating);
			updateVal["Intercept"]["ClassInXFloating"] = Json::Value(ddbInteractionSetList.intercept.ClassInXFloating);
			updateVal["Intercept"]["IntelligentClassFloating"] = Json::Value(ddbInteractionSetList.intercept.IntelligentClassFloating);
			updateVal["Intercept"]["ChangYanFloating"] = Json::Value(ddbInteractionSetList.intercept.ChangYanFloating);
			updateVal["Intercept"]["ChangYan5Floating"] = Json::Value(ddbInteractionSetList.intercept.ChangYan5Floating);
			updateVal["Intercept"]["Iclass30SidebarFloating"] = Json::Value(ddbInteractionSetList.intercept.Iclass30SidebarFloating);
			updateVal["Intercept"]["Iclass30Floating"] = Json::Value(ddbInteractionSetList.intercept.Iclass30Floating);
			updateVal["Intercept"]["SeewoDesktopSideBarFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoDesktopSideBarFloating);
			updateVal["Intercept"]["SeewoDesktopDrawingFloating"] = Json::Value(ddbInteractionSetList.intercept.SeewoDesktopDrawingFloating);
		}

		updateVal["~ConfigurationChange"] = Json::Value(change);
		updateVal["~KeepOpen"] = Json::Value(!close);
	}

	HANDLE fileHandle = NULL;
	if (!OccupyFileForWrite(&fileHandle, pluginPath + L"DesktopDrawpadBlocker\\interaction_configuration.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!SetEndOfFile(fileHandle))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	Json::StreamWriterBuilder writerBuilder;
	string jsonContent = "\xEF\xBB\xBF" + Json::writeString(writerBuilder, updateVal);

	DWORD bytesWritten = 0;
	if (!WriteFile(fileHandle, jsonContent.data(), static_cast<DWORD>(jsonContent.size()), &bytesWritten, NULL) || bytesWritten != jsonContent.size())
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	UnOccupyFile(&fileHandle);
	return true;
}

bool GetMemory()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	HANDLE fileHandle = NULL;
	if (!OccupyFileForRead(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	LARGE_INTEGER fileSize;
	if (!GetFileSizeEx(fileHandle, &fileSize))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	DWORD dwSize = static_cast<DWORD>(fileSize.QuadPart);
	string jsonContent = string(dwSize, '\0');

	DWORD bytesRead = 0;
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!ReadFile(fileHandle, &jsonContent[0], dwSize, &bytesRead, NULL) || bytesRead != dwSize)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	if (jsonContent.compare(0, 3, "\xEF\xBB\xBF") == 0) jsonContent = jsonContent.substr(3);
	UnOccupyFile(&fileHandle);

	istringstream jsonContentStream(jsonContent);
	Json::CharReaderBuilder readerBuilder;
	Json::Value updateVal;
	string jsonErr;

	if (Json::parseFromStream(readerBuilder, jsonContentStream, &updateVal, &jsonErr))
	{
		// Draw
		if (updateVal.isMember("Draw") && updateVal["Draw"].isObject())
		{
			// Brush1
			if (updateVal["Draw"].isMember("Brush1") && updateVal["Draw"]["Brush1"].isObject())
			{
				if (updateVal["Draw"]["Brush1"].isMember("Width") && updateVal["Draw"]["Brush1"]["Width"].isInt())
				{
					if (setlist.presetSetting.memoryWidth)
						stateMode.Pen.Brush1.width = updateVal["Draw"]["Brush1"]["Width"].asInt();
				}

				if (updateVal["Draw"]["Brush1"].isMember("Color") && updateVal["Draw"]["Brush1"]["Color"].isObject())
				{
					if (updateVal["Draw"]["Brush1"]["Color"].isMember("R") && updateVal["Draw"]["Brush1"]["Color"]["R"].isInt() && \
						updateVal["Draw"]["Brush1"]["Color"].isMember("G") && updateVal["Draw"]["Brush1"]["Color"]["G"].isInt() && \
						updateVal["Draw"]["Brush1"]["Color"].isMember("B") && updateVal["Draw"]["Brush1"]["Color"]["B"].isInt() && \
						updateVal["Draw"]["Brush1"]["Color"].isMember("A") && updateVal["Draw"]["Brush1"]["Color"]["A"].isInt())
					{
						if (setlist.presetSetting.memoryColor)
							stateMode.Pen.Brush1.color = RGBA(updateVal["Draw"]["Brush1"]["Color"]["R"].asInt(), updateVal["Draw"]["Brush1"]["Color"]["G"].asInt(), updateVal["Draw"]["Brush1"]["Color"]["B"].asInt(), updateVal["Draw"]["Brush1"]["Color"]["A"].asInt());
					}
				}
			}
			// Highlighter1
			if (updateVal["Draw"].isMember("Highlighter1") && updateVal["Draw"]["Highlighter1"].isObject())
			{
				if (updateVal["Draw"]["Highlighter1"].isMember("Width") && updateVal["Draw"]["Highlighter1"]["Width"].isInt())
				{
					if (setlist.presetSetting.memoryWidth)
						stateMode.Pen.Highlighter1.width = updateVal["Draw"]["Highlighter1"]["Width"].asInt();
				}

				if (updateVal["Draw"]["Highlighter1"].isMember("Color") && updateVal["Draw"]["Highlighter1"]["Color"].isObject())
				{
					if (updateVal["Draw"]["Highlighter1"]["Color"].isMember("R") && updateVal["Draw"]["Highlighter1"]["Color"]["R"].isInt() && \
						updateVal["Draw"]["Highlighter1"]["Color"].isMember("G") && updateVal["Draw"]["Highlighter1"]["Color"]["G"].isInt() && \
						updateVal["Draw"]["Highlighter1"]["Color"].isMember("B") && updateVal["Draw"]["Highlighter1"]["Color"]["B"].isInt() && \
						updateVal["Draw"]["Highlighter1"]["Color"].isMember("A") && updateVal["Draw"]["Highlighter1"]["Color"]["A"].isInt())
					{
						if (setlist.presetSetting.memoryColor)
							stateMode.Pen.Highlighter1.color = RGBA(updateVal["Draw"]["Highlighter1"]["Color"]["R"].asInt(), updateVal["Draw"]["Highlighter1"]["Color"]["G"].asInt(), updateVal["Draw"]["Highlighter1"]["Color"]["B"].asInt(), updateVal["Draw"]["Highlighter1"]["Color"]["A"].asInt());
					}
				}
			}
		}
	}
	else return false;

	return true;
}
bool SetMemory()
{
	lock_guard<mutex> settingsLock(settingsFileMutex);

	// 必须早于 OccupyFileForWrite：先读旧配置进缓存，再合并画笔记忆
	Json::Value& unifiedRoot = UnifiedRoot();
	if (unifiedRootLoadFailed) return false;

	Json::Value updateVal;
	{
		// Draw
		{
			// Brush1
			{
				updateVal["Draw"]["Brush1"]["Width"] = Json::Value(stateMode.Pen.Brush1.width);
				updateVal["Draw"]["Brush1"]["Color"]["R"] = Json::Value(static_cast<int>(stateMode.Pen.Brush1.color & 0xFF));
				updateVal["Draw"]["Brush1"]["Color"]["G"] = Json::Value(static_cast<int>((stateMode.Pen.Brush1.color >> 8) & 0xFF));
				updateVal["Draw"]["Brush1"]["Color"]["B"] = Json::Value(static_cast<int>((stateMode.Pen.Brush1.color >> 16) & 0xFF));
				updateVal["Draw"]["Brush1"]["Color"]["A"] = Json::Value(static_cast<int>((stateMode.Pen.Brush1.color >> 24) & 0xFF));
			}
			// Highlighter1
			{
				updateVal["Draw"]["Highlighter1"]["Width"] = Json::Value(stateMode.Pen.Highlighter1.width);
				updateVal["Draw"]["Highlighter1"]["Color"]["R"] = Json::Value(static_cast<int>(stateMode.Pen.Highlighter1.color & 0xFF));
				updateVal["Draw"]["Highlighter1"]["Color"]["G"] = Json::Value(static_cast<int>((stateMode.Pen.Highlighter1.color >> 8) & 0xFF));
				updateVal["Draw"]["Highlighter1"]["Color"]["B"] = Json::Value(static_cast<int>((stateMode.Pen.Highlighter1.color >> 16) & 0xFF));
				updateVal["Draw"]["Highlighter1"]["Color"]["A"] = Json::Value(static_cast<int>((stateMode.Pen.Highlighter1.color >> 24) & 0xFF));
			}
		}
	}

	HANDLE fileHandle = NULL;
	if (!OccupyFileForWrite(&fileHandle, userDataPath + L"settings.json"))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (SetFilePointer(fileHandle, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
	{
		UnOccupyFile(&fileHandle);
		return false;
	}
	if (!SetEndOfFile(fileHandle))
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	Json::StreamWriterBuilder writerBuilder;
	MergeJsonValue(unifiedRoot, updateVal);
	string jsonContent = "\xEF\xBB\xBF" + Json::writeString(writerBuilder, unifiedRoot);

	DWORD bytesWritten = 0;
	if (!WriteFile(fileHandle, jsonContent.data(), static_cast<DWORD>(jsonContent.size()), &bytesWritten, NULL) || bytesWritten != jsonContent.size())
	{
		UnOccupyFile(&fileHandle);
		return false;
	}

	UnOccupyFile(&fileHandle);
	return true;
}
