#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "LayerExBase.hpp"
#include "PlatformFile.h"
#include "TVPStorage.h"
#include "TVPApplication.h"
#include "TVPScript.h"
#include "TVPColor.h"
#include "UtilStreams.h"
#include "tjsBinarySerializer.h"
#include "tjsPackOne.h"

#include <memory>
#include <string>
#include <vector>

#define NCB_MODULE_NAME TJS_N("PackinOne.dll")

namespace
{
tjs_error StoragesLoadOctetCallback(tTJSVariant* result,
                                    tjs_int numparams,
                                    tTJSVariant** param,
                                    iTJSDispatch2* /*objthis*/)
{
    if (!result)
        return TJS_S_OK;
    if (numparams < 1 || !param[0] || param[0]->Type() == tvtVoid)
    {
        result->Clear();
        return TJS_S_OK;
    }
    const ttstr name(*param[0]);
    if (name.IsEmpty() || !TVPIsExistentStorage(name))
    {
        result->Clear();
        return TJS_S_OK;
    }
    try
    {
        std::unique_ptr<tTJSBinaryStream> stream(TVPCreateStream(name, TJS_BS_READ));
        if (!stream)
        {
            result->Clear();
            return TJS_S_OK;
        }
        const tjs_uint64 totalSize = stream->GetSize();
        tjs_uint64 offset = 0;
        if (numparams >= 2 && param[1] && param[1]->Type() != tvtVoid)
        {
            const tjs_int64 requested = param[1]->AsInteger();
            if (requested > 0)
                offset = static_cast<tjs_uint64>(requested);
        }
        if (offset >= totalSize)
        {
            tTJSVariantOctet* empty = TJSAllocVariantOctet(static_cast<const tjs_uint8*>(nullptr), 0);
            *result = empty;
            empty->Release();
            return TJS_S_OK;
        }
        tjs_uint64 readLen = totalSize - offset;
        if (numparams >= 3 && param[2] && param[2]->Type() != tvtVoid)
        {
            const tjs_int64 requested = param[2]->AsInteger();
            if (requested >= 0 && static_cast<tjs_uint64>(requested) < readLen)
                readLen = static_cast<tjs_uint64>(requested);
        }
        constexpr tjs_uint64 kMaxOctetBytes = 256ULL * 1024ULL * 1024ULL;
        if (readLen > kMaxOctetBytes || readLen > 0xFFFFFFFFULL)
        {
            result->Clear();
            return TJS_S_OK;
        }
        stream->SetPosition(offset);
        std::vector<tjs_uint8> buf(static_cast<size_t>(readLen));
        tjs_uint actual = readLen > 0 ? stream->Read(buf.data(), static_cast<tjs_uint>(readLen)) : 0;
        tTJSVariantOctet* oct = TJSAllocVariantOctet(actual > 0 ? buf.data() : nullptr, actual);
        *result = oct;
        oct->Release();
    }
    catch (...)
    {
        result->Clear();
    }
    return TJS_S_OK;
}

tjs_error StoragesSaveOctetCallback(tTJSVariant* result,
                                    tjs_int numparams,
                                    tTJSVariant** param,
                                    iTJSDispatch2* /*objthis*/)
{
    if (numparams < 2 || !param[0] || !param[1])
        return TJS_E_BADPARAMCOUNT;
    const ttstr name(*param[0]);
    std::vector<tjs_uint8> bytes;
    if (param[1]->Type() == tvtOctet)
    {
        tTJSVariantOctet* oct = param[1]->AsOctetNoAddRef();
        if (oct && oct->GetLength() > 0 && oct->GetData())
            bytes.assign(oct->GetData(), oct->GetData() + oct->GetLength());
    }
    else if (param[1]->Type() != tvtVoid)
    {
        const std::string s = ttstr(*param[1]).AsStdString();
        bytes.assign(s.begin(), s.end());
    }
    const ttstr norm = TVPNormalizeStorageName(name);
    const ttstr localDir = TVPGetLocallyAccessibleName(TVPExtractStoragePath(norm));
    if (!localDir.IsEmpty())
        TVPCreateFolders(localDir);
    std::unique_ptr<tTJSBinaryStream> stream(TVPCreateStream(norm, TJS_BS_WRITE));
    if (!stream)
        return TJS_E_FAIL;
    if (!bytes.empty())
    {
        if (bytes.size() > 0xFFFFFFFFULL)
            return TJS_E_FAIL;
        stream->WriteBuffer(bytes.data(), static_cast<tjs_uint>(bytes.size()));
    }
    if (result)
        *result = static_cast<tjs_int64>(bytes.size());
    return TJS_S_OK;
}

tjs_error ScriptsEncodeTBPSCallback(tTJSVariant* result,
                                    tjs_int numparams,
                                    tTJSVariant** param,
                                    iTJSDispatch2* /*objthis*/)
{
    if (!result)
        return TJS_S_OK;
    if (numparams < 1 || !param[0])
    {
        result->Clear();
        return TJS_S_OK;
    }
    const std::vector<tjs_uint8> packed = TJS::packone::WritePack(*param[0]);
    if (packed.size() > 0xFFFFFFFFULL)
        return TJS_E_FAIL;
    tTJSVariantOctet* oct = TJSAllocVariantOctet(packed.empty() ? nullptr : packed.data(),
                                                 static_cast<tjs_uint>(packed.size()));
    *result = oct;
    oct->Release();
    return TJS_S_OK;
}

tjs_error ScriptsDecodeTBPSCallback(tTJSVariant* result,
                                    tjs_int numparams,
                                    tTJSVariant** param,
                                    iTJSDispatch2* /*objthis*/)
{
    if (!result)
        return TJS_S_OK;
    if (numparams < 1 || !param[0] || param[0]->Type() != tvtOctet)
    {
        result->Clear();
        return TJS_S_OK;
    }
    tTJSVariantOctet* oct = param[0]->AsOctetNoAddRef();
    if (!oct || oct->GetLength() == 0 || !oct->GetData())
    {
        result->Clear();
        return TJS_S_OK;
    }
    const tjs_uint8* data = oct->GetData();
    const size_t len = oct->GetLength();
    if (TJS::packone::IsPackOne(data, len))
    {
        *result = TJS::packone::ParsePack(data, len);
        return TJS_S_OK;
    }
    if (len >= tTJSBinarySerializer::HEADER_LENGTH && len <= 0xFFFFFFFFULL &&
        tTJSBinarySerializer::IsBinary(data))
    {
        tTVPMemoryStream mem;
        mem.WriteBuffer(data, static_cast<tjs_uint>(len));
        mem.SetPosition(tTJSBinarySerializer::HEADER_LENGTH);
        tTJSBinarySerializer serializer;
        tTJSVariant* loaded = serializer.Read(&mem);
        if (loaded)
        {
            *result = *loaded;
            delete loaded;
        }
        else
        {
            result->Clear();
        }
        return TJS_S_OK;
    }
    if (TJS::packone::LooksLikeLegacyText(data, len))
    {
        std::string utf8;
        if (TJS::packone::DecodeLegacyText(data, len, utf8))
        {
            TVPExecuteExpression(ttstr(utf8), result);
            return TJS_S_OK;
        }
    }
    result->Clear();
    return TJS_S_OK;
}

tjs_error ClipboardSetAsEncodeImageCallback(tTJSVariant* result,
                                            tjs_int /*numparams*/,
                                            tTJSVariant** /*param*/,
                                            iTJSDispatch2* /*objthis*/)
{
    if (result)
        *result = 1;
    return TJS_S_OK;
}
} // namespace

static void InitPlugin_PackinOne()
{
    static const tjs_char* const kBundledModules[] = {
        TJS_N("fstat.dll"),
        TJS_N("LayerExMovie.dll"),
        TJS_N("scriptsEx.dll"),
        TJS_N("clipboardEx.dll"),
        TJS_N("addFont.dll"),
        TJS_N("csvParser.dll"),
        TJS_N("layerExBTOA.dll"),
        TJS_N("layerExImage.dll"),
        TJS_N("layerExRaster.dll"),
        TJS_N("saveStruct.dll"),
        TJS_N("shrinkCopy.dll"),
        TJS_N("binaryStream.dll"),
        TJS_N("systemEx.dll"),
    };
    for (const tjs_char* module : kBundledModules)
    {
        try
        {
            ncbAutoRegister::LoadModule(module);
        }
        catch (...)
        {
        }
    }

    try
    {
        tTJS* engine = TVPGetScriptEngine();
        if (!engine)
            return;
        // 以全局对象为上下文执行，使脚本内 typeof extSourceMap 等全局引用可用
        TVPExecuteScript(TJS_N("\
class AffineSourceMovie extends AffineSource {\
	var _movie;\
	var _width = 0;\
	var _height = 0;\
	var _lastOwner = true;\
	function AffineSourceMovie(window) {\
        super.AffineSource(window);\
	}\
	function createLayer(orig=void) {\
        var src = new global.Layer(_window, _pool);\
        if (orig != void)\
        {\
            src.assignImages(orig);\
            src.width = orig.width;\
            src.height = orig.height;\
            src.scale = orig.scale;\
        }\
        else\
        {\
            src.scale = 1.0;\
        }\
        return src;\
	}\
	function finalize()\
	{\
        if (_lastOwner)\
        {\
            clear();\
            invalidate _movie;\
        }\
	}\
	function clear()\
	{\
        notifyOwner(\"onMotionStop\");\
        onMovieStop();\
        if (typeof global.kag != \"undefined\" && global.kag !== void && global.kag.conductor !== void)\
            global.kag.conductor.trigger(\"movie_world_foremovie\");\
	}\
	function clone(newwindow, instance) {\
        if (newwindow === void)\
        {\
            newwindow = _window;\
        }\
        if (instance === void)\
        {\
            instance = new global.AffineSourceMovie(newwindow);\
        }\
        instance._movie = _movie;\
        instance._width = _width;\
        instance._height = _height;\
        _lastOwner = false;\
        super.clone(newwindow, instance);\
        return instance;\
	}\
	function canWaitMovie() {\
        return _movie.isPlayingMovie();\
	}\
	function isFlip() {\
        if (_movie.isPlayingMovie())\
        {\
            return true;\
        }\
        else\
        {\
            clear();\
            return false;\
        }\
	}\
	function stopMovie() {\
        _movie.stopMovie();\
	}\
	function drawAffine(target, mtx, src) {\
        (global.Layer.copyRect incontextof target)(0, 0, _movie, 0, 0, _width, _height);\
	}\
	function loadImages(storage,colorKey=clNone,options=void) {\
        _movie = createLayer();\
        _movie.openMovie(storage, false);\
        _movie.setSizeToImageSize();\
        _width = _movie.width;\
        _height = _movie.height;\
        _movie.startMovie(false);\
	}\
};\
if (typeof global.extSourceMap != \"undefined\") {\
    global.extSourceMap[\".WMV\"] = AffineSourceMovie;\
    global.extSourceMap[\".MPG\"] = AffineSourceMovie;\
    global.extSourceMap[\".MPEG\"] = AffineSourceMovie;\
}\
if (typeof global.SliceLayer == \"undefined\") {\
    class SliceLayer extends Layer {\
        var _sliceConfig;\
        function SliceLayer(window, parent) {\
            super.Layer(window, parent);\
            _sliceConfig = global.SliceLayer.Config;\
        }\
        property sliceConfig {\
            getter { return _sliceConfig; }\
            setter(v) { _sliceConfig = v; }\
        }\
        function foreachSlice(func, *) { func(this, *); }\
        function setSliceProp(name, value) { this[name] = value; }\
    }\
    SliceLayer.Config = %[ height: 2048, minimal: 256, layer: Layer ];\
    global.SliceLayer = SliceLayer;\
}\
        "), engine->GetGlobalNoAddRef());
    }
    catch (...)
    {
    }
}

NCB_PRE_REGIST_CALLBACK(InitPlugin_PackinOne);
NCB_ATTACH_FUNCTION(loadOctet, Storages, StoragesLoadOctetCallback);
NCB_ATTACH_FUNCTION(saveOctet, Storages, StoragesSaveOctetCallback);
NCB_ATTACH_FUNCTION(encodeTBPS, Scripts, ScriptsEncodeTBPSCallback);
NCB_ATTACH_FUNCTION(decodeTBPS, Scripts, ScriptsDecodeTBPSCallback);
NCB_ATTACH_FUNCTION(setAsEncodeImage, Clipboard, ClipboardSetAsEncodeImageCallback);
