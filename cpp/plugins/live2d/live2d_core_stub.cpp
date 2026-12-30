// live2d_core_stub.cpp
// Fallback Live2DModelCore implementation when Cubism Core SDK is not present.
#include "live2d_core.h"

namespace krkrwgpu3
{
Live2DModelCore::~Live2DModelCore()
{
    Destroy();
}

bool Live2DModelCore::Load(const uint8_t* /*mocBytes*/, size_t /*size*/)
{
    return false;
}

int Live2DModelCore::GetParameterCount() const { return 0; }
const char* Live2DModelCore::GetParameterId(int /*index*/) const { return ""; }
float Live2DModelCore::GetParameterValue(int /*index*/) const { return 0.0f; }
void Live2DModelCore::SetParameterValue(int /*index*/, float /*value*/) {}
float Live2DModelCore::GetParameterMin(int /*index*/) const { return 0.0f; }
float Live2DModelCore::GetParameterMax(int /*index*/) const { return 0.0f; }
float Live2DModelCore::GetParameterDefault(int /*index*/) const { return 0.0f; }

int Live2DModelCore::GetPartCount() const { return 0; }
const char* Live2DModelCore::GetPartId(int /*index*/) const { return ""; }
float Live2DModelCore::GetPartOpacity(int /*index*/) const { return 0.0f; }
void Live2DModelCore::SetPartOpacity(int /*index*/, float /*value*/) {}

int Live2DModelCore::GetDrawableCount() const { return 0; }
int Live2DModelCore::GetOffscreenCount() const { return 0; }
const char* Live2DModelCore::GetDrawableId(int /*drawable*/) const { return ""; }
int Live2DModelCore::GetDrawableVertexCount(int /*drawable*/) const { return 0; }
const float* Live2DModelCore::GetDrawableVertexPositions(int /*drawable*/) const { return nullptr; }
const float* Live2DModelCore::GetDrawableVertexUvs(int /*drawable*/) const { return nullptr; }
int Live2DModelCore::GetDrawableIndexCount(int /*drawable*/) const { return 0; }
const unsigned short* Live2DModelCore::GetDrawableIndices(int /*drawable*/) const { return nullptr; }
int Live2DModelCore::GetDrawableMaskCount(int /*drawable*/) const { return 0; }
const int* Live2DModelCore::GetDrawableMasks(int /*drawable*/) const { return nullptr; }
bool Live2DModelCore::IsDrawableInvertedMask(int /*drawable*/) const { return false; }
bool Live2DModelCore::IsDrawableVisible(int /*drawable*/) const { return false; }
bool Live2DModelCore::IsDrawableCulling(int /*drawable*/) const { return false; }
float Live2DModelCore::GetDrawableOpacity(int /*drawable*/) const { return 0.0f; }
const float* Live2DModelCore::GetDrawableMultiplyColors(int /*drawable*/) const
{
    static const float kOne[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    return kOne;
}
int Live2DModelCore::GetDrawableTextureIndex(int /*drawable*/) const { return -1; }
int Live2DModelCore::GetDrawableBlendMode(int /*drawable*/) const { return 0; }
const int* Live2DModelCore::GetDrawablePartIndices() const { return nullptr; }
const int* Live2DModelCore::GetDrawableRenderOrders() const { return nullptr; }

float Live2DModelCore::GetCanvasWidth() const { return 0.0f; }
float Live2DModelCore::GetCanvasHeight() const { return 0.0f; }
float Live2DModelCore::GetPixelsPerUnit() const { return 0.0f; }
float Live2DModelCore::GetCanvasOriginX() const { return 0.0f; }
float Live2DModelCore::GetCanvasOriginY() const { return 0.0f; }

void Live2DModelCore::Update() {}
void Live2DModelCore::ResetModel() {}
void Live2DModelCore::Destroy() {}
} // namespace krkrwgpu3
