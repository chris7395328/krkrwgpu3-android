// dmmcloud.cpp
// Offline DMMCloud compatibility class supporting both static and instance calls.

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"

#define NCB_MODULE_NAME TJS_N("dmmcloud.dll")

namespace
{
tjs_error ReturnFalse(tTJSVariant* result,
                      tjs_int /*numparams*/,
                      tTJSVariant** /*param*/,
                      iTJSDispatch2* /*objthis*/)
{
    if (result)
        *result = 0;
    return TJS_S_OK;
}

class DMMCloud
{
public:
    DMMCloud() = default;
    ~DMMCloud() = default;

    static tjs_error open_store(tTJSVariant* result,
                                tjs_int numparams,
                                tTJSVariant** param,
                                iTJSDispatch2* objthis)
    {
        return ReturnFalse(result, numparams, param, objthis);
    }
    static tjs_error launch_ime(tTJSVariant* result,
                                tjs_int numparams,
                                tTJSVariant** param,
                                iTJSDispatch2* objthis)
    {
        return ReturnFalse(result, numparams, param, objthis);
    }
    static tjs_error close_ime(tTJSVariant* result,
                               tjs_int numparams,
                               tTJSVariant** param,
                               iTJSDispatch2* objthis)
    {
        return ReturnFalse(result, numparams, param, objthis);
    }
    static tjs_error new_window(tTJSVariant* result,
                                tjs_int numparams,
                                tTJSVariant** param,
                                iTJSDispatch2* objthis)
    {
        return ReturnFalse(result, numparams, param, objthis);
    }
    static tjs_error new_tab(tTJSVariant* result,
                             tjs_int numparams,
                             tTJSVariant** param,
                             iTJSDispatch2* objthis)
    {
        return ReturnFalse(result, numparams, param, objthis);
    }
    static tjs_error getDcgpGameRaw(tTJSVariant* result,
                                    tjs_int /*numparams*/,
                                    tTJSVariant** /*param*/,
                                    iTJSDispatch2* /*objthis*/)
    {
        if (result)
            *result = TJS_N("dcgp_game");
        return TJS_S_OK;
    }
    void finalize() {}
};
} // namespace

NCB_REGISTER_CLASS(DMMCloud)
{
    NCB_CONSTRUCTOR(());
    NCB_METHOD_RAW_CALLBACK(open_store, &DMMCloud::open_store, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(launch_ime, &DMMCloud::launch_ime, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(close_ime, &DMMCloud::close_ime, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(new_window, &DMMCloud::new_window, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(new_tab, &DMMCloud::new_tab, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(dcgp_game, &DMMCloud::getDcgpGameRaw, TJS_STATICMEMBER);
    NCB_METHOD(finalize);
}
