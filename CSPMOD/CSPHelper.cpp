#include "CSPHelper.h"
#include"CSPMOD.h"
#include"AddressTable.h"
#include"LayerObject.h"
#include"DUI/Dialog/ApplyEffects_Dlg.h"
#include"duilib/duilib.h"
#include"CspData.h"
#include"AppSettings.h"

#include"DUI/Dialog/CheckFunction_Dlg.h"
#include"DUI/Dialog/About_Dlg.h"
#include"DUI/Dialog/ColWheelWnd.h"
#include"ScriptAction_ApplyEffects.h"
#include"ScriptAction_ApplyEffectLayers.h"
#include <filesystem>
#include <shellapi.h>

namespace
{
uintptr_t queuedCanvas = 0;
uintptr_t queuedLayer = 0;

void OpenClipCleanup()
{
    wchar_t executable[32768];
    const auto count = ::GetModuleFileNameW(nullptr, executable, _countof(executable));
    if (count && count < _countof(executable))
    {
        const auto cleaner = std::filesystem::path(executable).parent_path() / L"ClipCleanup.exe";
        const auto result = ::ShellExecuteW(reinterpret_cast<HWND>(CspData::GetNativeWindowHandle()),
            L"open", cleaner.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) > 32)
            return;
    }
    auto& lang = ui::GlobalManager::Instance().Lang();
    ::MessageBoxW(reinterpret_cast<HWND>(CspData::GetNativeWindowHandle()),
        lang.GetStringViaID(L"STRID_CLIPCLEANUP_MISSING").c_str(),
        lang.GetStringViaID(L"STRID_HELPERMENU_CLIPCLEANUP").c_str(), MB_OK | MB_ICONWARNING);
}

void ShowApplyEffectLayersResult(ScriptAction_ApplyEffectLayers::Result result)
{
    if (result == ScriptAction_ApplyEffectLayers::Result::Success ||
        result == ScriptAction_ApplyEffectLayers::Result::Cancelled)
        return;

    const wchar_t* messageId = L"STRID_APPLYEFFECTLAYERS_FAILED";
    UINT buttons = MB_OK | MB_ICONWARNING;
    switch (result)
    {
    case ScriptAction_ApplyEffectLayers::Result::ScratchFailed:
        messageId = L"STRID_EFFECT_SCRATCH_FAILED"; break;
    case ScriptAction_ApplyEffectLayers::Result::ReturnFailed:
        messageId = L"STRID_EFFECT_RETURN_FAILED"; break;
    case ScriptAction_ApplyEffectLayers::Result::RenameUnverified:
        messageId = L"STRID_EFFECT_RENAME_FAILED"; break;
    case ScriptAction_ApplyEffectLayers::Result::RemoveUnverified:
        messageId = L"STRID_EFFECT_REMOVE_FAILED"; break;
    case ScriptAction_ApplyEffectLayers::Result::PasteUnverified:
        messageId = L"STRID_EFFECT_PASTE_UNVERIFIED"; break;
    case ScriptAction_ApplyEffectLayers::Result::Unavailable:
        messageId = L"STRID_APPLYEFFECTLAYERS_UNAVAILABLE";
        break;
    case ScriptAction_ApplyEffectLayers::Result::InvalidSelection:
        messageId = L"STRID_APPLYEFFECTLAYERS_INVALID";
        break;
    case ScriptAction_ApplyEffectLayers::Result::NoTargetLayers:
        messageId = L"STRID_APPLYEFFECTLAYERS_NOTARGET";
        break;
    case ScriptAction_ApplyEffectLayers::Result::ProgressUnavailable:
        messageId = L"STRID_EFFECT_NO_PROGRESS";
        break;
    case ScriptAction_ApplyEffectLayers::Result::OperationFailed:
    case ScriptAction_ApplyEffectLayers::Result::Success:
    default:
        break;
    }

    std::wstring title = ui::GlobalManager::Instance().Lang().GetStringViaID(
        L"STRID_APPLYEFFECTLAYERS_TITLE");
    std::wstring message = ui::GlobalManager::Instance().Lang().GetStringViaID(messageId);
    if (title.empty())
        title = L"Apply Effects Layers";
    if (message.empty())
        message = L"The operation could not be completed.";
    ::MessageBoxW(reinterpret_cast<HWND>(CspData::GetNativeWindowHandle()),
                      message.c_str(), title.c_str(), buttons);
}
}

void CSPHelper::Init()
{
	void* funcAddr= AddressTable::GetAddress("CSPHelper_Entrance");
	if(funcAddr)
		CSPMOD::Hook(funcAddr, OnClickEntrance,(void**)&orig_OnClickEntrance);
}




//重要！！！！！！！！！
//LayerObject在原CSP实现中是有引用计数的共享指针.
//在调用原CSP函数的时候，需要所有有引用计数的入参增加引用计数！！

void CSPHelper::OnClickEntrance()
{


    //auto curLayer = LayerObject::GetCurrentLayer();
    //printf("CurLayerIsAjdustLayer:%d\n", *(uint8_t*)(curLayer.ptr + 0x10)&0x01);
    //return;




    POINT p = {};
    ::GetCursorPos(&p);


    //右键弹出菜单
    ui::Menu* menu = new ui::Menu(nullptr);
    menu->SetSkinFolder(L"cspHelper_default");
    DString xml(L"HelperMenu.xml");


 

    menu->ShowMenu(xml, { p.x-10,p.y+4 });
    HWND child = menu->NativeWnd()->GetHWND();
    ::SetWindowLongPtr(child, GWLP_HWNDPARENT, (LONG_PTR)CspData::GetNativeWindowHandle());
    ::UpdateWindow(child);

    ui::MenuItem* helperMenu_applyEffects = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_applyEffects"));
    ui::MenuItem* helperMenu_applyEffectLayers = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_applyEffectLayers"));
    auto* applyInPlace = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_applyInPlace"));
    ui::MenuItem* helperMenu_checkFunctions = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_checkFunctions"));
    ui::MenuItem* cleanup = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_clipCleanup"));
    ui::MenuItem* helperMenu_about = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_about"));

    ui::MenuItem* helperMenu_colorWheel = dynamic_cast<ui::MenuItem*>(menu->FindControl(L"helperMenu_colorWheel"));
    
    ui::UiSize sizeMax(9999, 9999);
    int32_t maxW = 0;
    if (helperMenu_applyEffects)
    {
        int32_t curW =helperMenu_applyEffects->EstimateSize(sizeMax).cx.GetInt32();
        if (curW > maxW)maxW = curW;
        if (!ScriptAction_ApplyEffects::IsEnabled())
            helperMenu_applyEffects->SetEnabled(false);
    }
    if (helperMenu_applyEffectLayers)
    {
        int32_t curW = helperMenu_applyEffectLayers->EstimateSize(sizeMax).cx.GetInt32();
        if (curW > maxW)maxW = curW;
        if (!ScriptAction_ApplyEffectLayers::Available() ||
            !AppSettings::GetFunctionEnableScript_ApplyEffectLayers())
            helperMenu_applyEffectLayers->SetEnabled(false);
    }
    if (helperMenu_checkFunctions)
    {
        int32_t curW = helperMenu_checkFunctions->EstimateSize(sizeMax).cx.GetInt32();
        if (curW > maxW)maxW = curW;
    }
    if (helperMenu_about)
    {
        int32_t curW = helperMenu_about->EstimateSize(sizeMax).cx.GetInt32();
        if (curW > maxW)maxW = curW;
    }
    if (helperMenu_colorWheel)
    {
        int32_t curW = helperMenu_colorWheel->EstimateSize(sizeMax).cx.GetInt32();
        if (curW > maxW)maxW = curW;
    }

    ui::MenuItem* helperMenuItems[] = {
        helperMenu_applyEffects,
        helperMenu_applyEffectLayers,
        applyInPlace,
        cleanup,
        helperMenu_checkFunctions,
        helperMenu_about,
        helperMenu_colorWheel
    };
    if (applyInPlace)
    {
        const auto width = applyInPlace->EstimateSize(sizeMax).cx.GetInt32();
        if (width > maxW) maxW = width;
        applyInPlace->SetEnabled(ScriptAction_ApplyEffectLayers::Available() &&
            AppSettings::GetFunctionEnableScript_ApplyEffectLayers() && !ScriptAction_ApplyEffectLayers::HasTransfer());
        applyInPlace->AttachClick([](const ui::EventArgs&) {
            if (AppSettings::GetFunctionEnableScript_ApplyEffectLayers() && !ScriptAction_ApplyEffectLayers::HasTransfer())
                ShowApplyEffectLayersResult(ScriptAction_ApplyEffectLayers::Run(false));
            return true;
        });
    }
    if (cleanup)
    {
        const auto width = cleanup->EstimateSize(sizeMax).cx.GetInt32();
        if (width > maxW) maxW = width;
        cleanup->AttachClick([](const ui::EventArgs&) {
            OpenClipCleanup();
            return true;
        });
    }
    for (ui::MenuItem* helperMenuItem : helperMenuItems)
    {
        if (helperMenuItem)
            helperMenuItem->SetFixedWidth(ui::UiFixedInt(maxW), true, false);
    }


    if (helperMenu_colorWheel)
        helperMenu_colorWheel->SetVisible(isProUser());

    ////设置部分项目的显隐
    //if (AppSettings::GetIns().GetWindowTransparent())
    //{
    //    if (windowMenu_hideWindowBorder)windowMenu_hideWindowBorder->SetVisible(false);
    //}
    //else
    //{
    //    if (windowMenu_showWindowBorder)windowMenu_showWindowBorder->SetVisible(false);
    //}


    //添加按钮功能
    if (helperMenu_applyEffects)helperMenu_applyEffects->AttachClick(
        [](const ui::EventArgs&)->bool {
            ApplyEffects_Dlg::Start();
            return true;
        });
    if (helperMenu_applyEffectLayers)helperMenu_applyEffectLayers->AttachClick(
        [](const ui::EventArgs&)->bool {
            if (!AppSettings::GetFunctionEnableScript_ApplyEffectLayers())
                return true;
            if (queuedCanvas || ScriptAction_ApplyEffectLayers::HasTransfer())
                return true;
            queuedCanvas = LayerObject::GetCurrentRoot().ptr;
            queuedLayer = LayerObject::GetCurrentLayer().ptr;
            auto timer = ::SetTimer(nullptr, 0, 150, [](HWND, UINT, UINT_PTR id, DWORD) {
                ::KillTimer(nullptr, id);
                const bool matches = queuedCanvas && LayerObject::GetCurrentRoot().ptr == queuedCanvas &&
                    LayerObject::GetCurrentLayer().ptr == queuedLayer;
                queuedCanvas = queuedLayer = 0;
                if (matches) ShowApplyEffectLayersResult(ScriptAction_ApplyEffectLayers::Run());
            });
            if (!timer) {
                queuedCanvas = queuedLayer = 0;
                ShowApplyEffectLayersResult(ScriptAction_ApplyEffectLayers::Result::Unavailable);
            }
            return true;
        });
    if (helperMenu_checkFunctions)helperMenu_checkFunctions->AttachClick(
        [](const ui::EventArgs&)->bool {
            CheckFunction_Dlg::ShowModalDlg();
            return true;
        });
    if (helperMenu_about)helperMenu_about->AttachClick(
        [](const ui::EventArgs&)->bool {
            About_Dlg::ShowModalDlg();
            return true;
        });
    if (helperMenu_colorWheel)helperMenu_colorWheel->AttachClick(
        [](const ui::EventArgs&)->bool {
            ColWheelWnd::ShowForm();
            return true;
        });













	//ScriptAction_ApplyEffects script;
	//if(script.CheckHasEffects())
	//	script.DoAction();
	
}
