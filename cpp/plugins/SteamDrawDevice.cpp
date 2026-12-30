// SteamDrawDevice.cpp
// Exposes DualDrawDevice_2 and DualDrawDevice_Z backed by tTVPBasicDrawDevice
// so Window.drawDevice assignment works on the native presentation backend.

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "DrawDevice.h"
#include "TVPScript.h"
#include "tjsNativeWindow.h"

#define NCB_MODULE_NAME TJS_N("SteamDrawDevice.dll")

namespace
{
class DualDrawDeviceBase
{
protected:
    tTVPBasicDrawDevice* device_ = nullptr;
    tjs_int preferredDrawer_ = 1; // dtDrawDib
    tjs_int drawer_ = 1;

public:
    DualDrawDeviceBase() : device_(new tTVPBasicDrawDevice()) {}
    virtual ~DualDrawDeviceBase()
    {
        if (device_)
        {
            device_->Destruct();
            device_ = nullptr;
        }
    }

    tjs_int64 getInterface() const
    {
        return reinterpret_cast<tjs_int64>(static_cast<iTVPDrawDevice*>(device_));
    }

    tjs_int getPreferredDrawer() const { return preferredDrawer_; }
    void setPreferredDrawer(tjs_int type) { preferredDrawer_ = type; }
    tjs_int getDrawer() const { return drawer_; }

    void recreate()
    {
        // Native presentation backend manages its own surface lifecycle.
    }

    void finalize() {}

    void applyCtorArgs(tjs_int numparams, tTJSVariant** param)
    {
        if (numparams >= 1 && param && param[0])
        {
            if (param[0]->Type() == tvtInteger)
                preferredDrawer_ = static_cast<tjs_int>(param[0]->AsInteger());
        }
    }
};

class DualDrawDevice_2 : public DualDrawDeviceBase
{
public:
    static tjs_error factory(DualDrawDevice_2** result,
                             tjs_int numparams,
                             tTJSVariant** param,
                             iTJSDispatch2* /*objthis*/)
    {
        if (!result)
            return TJS_E_INVALIDPARAM;
        auto* inst = new DualDrawDevice_2();
        inst->applyCtorArgs(numparams, param);
        *result = inst;
        return TJS_S_OK;
    }
};

class DualDrawDevice_Z : public DualDrawDeviceBase
{
public:
    static tjs_error factory(DualDrawDevice_Z** result,
                             tjs_int numparams,
                             tTJSVariant** param,
                             iTJSDispatch2* /*objthis*/)
    {
        if (!result)
            return TJS_E_INVALIDPARAM;
        auto* inst = new DualDrawDevice_Z();
        inst->applyCtorArgs(numparams, param);
        *result = inst;
        return TJS_S_OK;
    }
};

void MirrorClassOntoWindow(const tjs_char* className)
{
    iTJSDispatch2* global = TVPGetScriptDispatch();
    if (!global)
        return;

    tTJSVariant windowVar;
    tTJSVariant classVar;
    if (TJS_SUCCEEDED(global->PropGet(TJS_MEMBERMUSTEXIST, TJS_N("Window"), nullptr, &windowVar,
                                      global)) &&
        windowVar.Type() == tvtObject &&
        TJS_SUCCEEDED(global->PropGet(TJS_MEMBERMUSTEXIST, className, nullptr, &classVar, global)) &&
        classVar.Type() == tvtObject)
    {
        iTJSDispatch2* windowObj = windowVar.AsObjectNoAddRef();
        if (windowObj)
            windowObj->PropSet(TJS_MEMBERENSURE, className, nullptr, &classVar, windowObj);
    }
    global->Release();
}

void PostRegist_SteamDrawDevice()
{
    MirrorClassOntoWindow(TJS_N("DualDrawDevice_2"));
    MirrorClassOntoWindow(TJS_N("DualDrawDevice_Z"));
}
} // namespace

NCB_REGISTER_CLASS(DualDrawDevice_2)
{
    Factory(&DualDrawDevice_2::factory);
    NCB_PROPERTY_RO(interface, getInterface);
    NCB_PROPERTY(preferredDrawer, getPreferredDrawer, setPreferredDrawer);
    NCB_PROPERTY_RO(drawer, getDrawer);
    NCB_METHOD(recreate);
    NCB_METHOD(finalize);
    Variant(TJS_N("dtNone"), 0);
    Variant(TJS_N("dtDrawDib"), 1);
    Variant(TJS_N("dtDBGDI"), 2);
    Variant(TJS_N("dtDBDD"), 3);
    Variant(TJS_N("dtDBD3D"), 4);
}

NCB_REGISTER_CLASS(DualDrawDevice_Z)
{
    Factory(&DualDrawDevice_Z::factory);
    NCB_PROPERTY_RO(interface, getInterface);
    NCB_PROPERTY(preferredDrawer, getPreferredDrawer, setPreferredDrawer);
    NCB_PROPERTY_RO(drawer, getDrawer);
    NCB_METHOD(recreate);
    NCB_METHOD(finalize);
    Variant(TJS_N("dtNone"), 0);
    Variant(TJS_N("dtDrawDib"), 1);
    Variant(TJS_N("dtDBGDI"), 2);
    Variant(TJS_N("dtDBDD"), 3);
    Variant(TJS_N("dtDBD3D"), 4);
}

NCB_POST_REGIST_CALLBACK(PostRegist_SteamDrawDevice);
