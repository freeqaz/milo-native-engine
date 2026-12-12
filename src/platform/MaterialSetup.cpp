// DC3 Native Port — Material Setup
// Fills MaterialUniforms, resolves texture views, and builds sampler descriptors
// for both primary materials and multi-pass materials.

#include "platform/MaterialSetup.h"
#include "platform/LookProfile.h"
#include "platform/GameRenderHook.h"
#include "platform/MeshGpuCache.h"
#include "rndobj/Cam.h"
#include "platform/Rnd_Wgpu.h"
#include "platform/TexGpu.h"
#include "gfx/FrameCapture.h"
#include "gfx/AmbientAlpha.h"
#include "gfx/ColorModW.h"
#include "rndobj/Mat.h"
#include "platform/rndshape/RndShape.h"
#include "platform/LookProfile.h"
#include "rndobj/CubeTex.h"
#include "math/Mtx.h"

#include <cstring>
#include <cmath>
#include <algorithm>
#include <limits>
#include <cstdio>

// Detect venue TV/arcade screen materials that expect a dynamically-assigned
// Kinect camera texture (video_recorder.srec). On Xbox, the ScreenRecorder fills
// Screen.tex with the Kinect feed; on native there is no Kinect. Materials whose
// name ends with "Screen.mat" and lack a diffuse texture should render as opaque
// black (TV is off) rather than the white material base color.
static bool IsScreenMaterial(const char* name) {
    if (!name) return false;
    const char* dot = strstr(name, "Screen.mat");
    // Match names like "Screen.mat", "Arcade_A_Screen.mat", "pinball_Screen.mat"
    return dot && dot[10] == '\0';
}

// Simple render mode (MILO_SIMPLE_RENDER=1): skip multiply override, force prelit,
// minimal material processing. For isolating shader/blend regressions.
static bool sSimpleRender = false;
static bool sSimpleRenderChecked = false;
static bool IsSimpleRender() {
    if (!sSimpleRenderChecked) {
        sSimpleRender = (getenv("MILO_SIMPLE_RENDER") != nullptr);
        sSimpleRenderChecked = true;
        if (sSimpleRender) printf("DC3 Native: SIMPLE RENDER MODE enabled\n");
    }
    return sSimpleRender;
}

// Helper: resolve a material texture map, triggering upload if needed
static wgpu::TextureView ResolveMap(RndTex* tex, wgpu::TextureView& fallback) {
    if (!tex) return fallback;
    tex->PresyncBitmap();
    wgpu::TextureView v = GetGpuTexView(tex);
    return v ? v : fallback;
}

// TexGen mode + the 2x3 texture transform the vertex shader applies for the
// transform-driven modes. Shared by the primary material and every NextPass
// material: a pass whose mode is kTexGenXfm but whose rows are left zero maps
// every vertex to the same texel.
template <class MatT>
static void FillTexGen(const MatT& mat, MaterialUniforms& uni) {
    uni.texGenMode = (float)mat->GetTexGen();
    if (mat->GetTexGen() == kTexGenXfm || mat->GetTexGen() == kTexGenXfmOrigin ||
        mat->GetTexGen() == kTexGenProjected) {
        const Transform& xfm = mat->TexXfm();
        uni.texXfmRow0[0] = xfm.m.x.x; uni.texXfmRow0[1] = xfm.m.x.y;
        uni.texXfmRow0[2] = xfm.v.x;   uni.texXfmRow0[3] = xfm.v.z;
        uni.texXfmRow1[0] = xfm.m.y.x; uni.texXfmRow1[1] = xfm.m.y.y;
        uni.texXfmRow1[2] = xfm.v.y;   uni.texXfmRow1[3] = 0.0f;
        // Xbox MakeTex3 rows for centered and origin-relative UV transforms.
        rndshape::MatRetailTexXfmRows(mat, uni.texXfmRow0, uni.texXfmRow1);
    }
}

// RB3's retail material terms (rndshape::MatRetailTerms, doc section 12):
// the uniforms the shader's retail branch reads, and the normal, specular and
// rim maps bound in the slots the dc3 model would use. The dc3 model's own
// fields (hasNormalMap, specularPower, rimColor, ...) stay zero for these
// materials, so its terms never run on top of the retail ones.
// Returns RetailMatTerms::flipNormal, which goes in bit 10 of colorMod.w
// (FillFlipNormal, after FillColorMod assigns w).
template <class MatT>
static bool FillRetailTerms(const MatT& mat, MaterialUniforms& uni,
                            WgpuRnd::MaterialTexViews& views) {
    rndshape::RetailMatTerms t;
    if (!rndshape::MatRetailTerms(mat, t)) return false;
    if (t.specular) {
        uni.retailSpec[0] = t.specular_rgb[0];
        uni.retailSpec[1] = t.specular_rgb[1];
        uni.retailSpec[2] = t.specular_rgb[2];
    }
    uni.retailSpec[3] = t.specularPower;
    if (t.rim) {
        uni.retailRim[0] = t.rim_rgb[0];
        uni.retailRim[1] = t.rim_rgb[1];
        uni.retailRim[2] = t.rim_rgb[2];
    }
    uni.retailRim[3] = t.rimPower;
    uni.retailFlags[0] = t.perPixel ? 1.0f : 0.0f;
    uni.retailFlags[1] = t.normalMap ? 1.0f : 0.0f;
    uni.retailFlags[2] = t.specularMap ? 1.0f : 0.0f;
    uni.retailFlags[3] = t.rimMap ? 1.0f : 0.0f;
    if (t.perPixel) uni.deNormal = t.deNormal;
    if (t.normalMap) views.normal = ResolveMap(t.normalTex, gWgpuRnd->FlatNormalTexView());
    if (t.specularMap) views.specular = ResolveMap(t.specularTex, gWgpuRnd->WhiteTexView());
    if (t.rimMap) views.rim = ResolveMap(t.rimTex, gWgpuRnd->WhiteTexView());
    return t.flipNormal;
}

// RB3's material colour modulation (rndshape::MatColorMod): the three colours
// as RGBA8 in colorMod.xyz and the mode in colorMod.w (low byte; bit 8 is the
// band-selector flag below), which the shader's
// colorModScale / colorModAlpha read. Zero (none) for DC3 materials.
static uint32_t PackUnorm8(const float c[4]) {
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        float x = c[k] < 0.0f ? 0.0f : (c[k] > 1.0f ? 1.0f : c[k]);
        v |= (uint32_t)(x * 255.0f + 0.5f) << (8 * k);
    }
    return v;
}

template <class MatT>
static void FillColorMod(const MatT& mat, MaterialUniforms& uni) {
    float c[3][4] = {};
    const int mode = rndshape::MatColorMod(mat, c);
    if (mode == 0) return;
    for (int i = 0; i < 3; i++) uni.colorMod[i] = PackUnorm8(c[i]);
    uni.colorMod[3] = (uint32_t)mode;
    // Bit 8: the texel alpha is a band selector, not coverage, so the shader's
    // alpha fringe fade skips it (rndshape::ColorModAlphaIsBandSelector).
    if (rndshape::ColorModAlphaIsBandSelector(mat, mode)) uni.colorMod[3] |= kColorModWBandSelectorBit;
}

// World refraction (rndshape::MatRefract, dc3-backend-for-rb3-wii.md
// section 22): the strength goes in the high half of colorMod.w as an f16
// (the shader's refractStrength; the low half is the colour-mod mode) and the
// refract normal map in binding 11. The frame it refracts is bound per draw
// (WgpuRnd::RefractFrameView).
static uint32_t FloatToHalfBits(float f) {
    uint32_t x;
    std::memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int exp = (int)((x >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return sign;                // below the f16 normal range
    if (exp >= 31) return sign | 0x7BFFu;     // the largest finite f16
    uint32_t h = sign | ((uint32_t)exp << 10) | (mant >> 13);
    if (mant & 0x1000u) h++;                  // round to nearest
    return h;
}

template <class MatT>
static void FillRefract(const MatT& mat, MaterialUniforms& uni,
                        WgpuRnd::MaterialTexViews& views) {
    rndshape::RefractTerms r;
    if (!rndshape::MatRefract(mat, r)) return;
    uni.colorMod[3] |= FloatToHalfBits(r.strength) << kColorModWRefractStrengthShift;
    views.refractNormal = ResolveMap(r.normalTex, gWgpuRnd->FlatNormalTexView());
}

// Screen-aligned texture coordinates (rndshape::MatScreenAligned): bit 9 of
// colorMod.w (the low byte is the colour-mod mode, bit 8 the band selector,
// the high half the refraction strength), which the vertex shader reads as
// materialScreenAligned and answers by feeding the vertex's screen position,
// not its UV, to the texgen rows. Set after FillColorMod, which assigns w.
template <class MatT>
static void FillScreenAligned(const MatT& mat, MaterialUniforms& uni) {
    if (rndshape::MatScreenAligned(mat)) uni.colorMod[3] |= kColorModWScreenAlignedBit;
}

// DC3's flip_normal (ShaderOptions bit 54, RndShaderStandard::CalcShaderOpts:
// a per-pixel lit material with GetCull() == kCullBackwards): bit 10 of
// colorMod.w, which the vertex shaders read as materialFlipNormal and answer
// by negating the world normal, so the bitangent crossed from it flips too
// and the tangent does not, as the shipped microcode does
// (dc3-retail-lighting.md section 11). Set after FillColorMod.
static void FillFlipNormal(bool flipNormal, MaterialUniforms& uni) {
    if (flipNormal) uni.colorMod[3] |= kColorModWFlipNormalBit;
}

// fade_out (RndMat mFadeout, rndshape::MatFadesOut): bit 11 of colorMod.w
// (gfx/ColorModW.h), which the fragment shader reads as materialFadesOut and answers by scaling
// its output alpha by the environ's left/right fade (SceneUniforms
// lrFadeLeft/lrFadeRight). Set after FillColorMod.
template <class MatT>
static void FillFadeOut(const MatT& mat, MaterialUniforms& uni) {
    if (rndshape::MatFadesOut(mat)) uni.colorMod[3] |= kColorModWFadesOutBit;
}

// The ambient constant c1's source (rndshape::MatAmbientIsEnviron, retail
// NgMat::SetupAmbient, band.exe TU5 fn_824A9090 +0x18): bit 12 of colorMod.w
// (gfx/ColorModW.h), which the fragment shader reads in retailC1Alpha and
// answers by multiplying the output alpha by the scene ambient's w, the
// current environ's ambient alpha. Taken from the material's own use_environ,
// not from the shader's prelit / unlit terms, which the native text and
// overlay heuristics force. Set after FillColorMod.
template <class MatT>
static void FillAmbientSource(const MatT& mat, MaterialUniforms& uni) {
    if (rndshape::MatAmbientIsEnviron(mat)) uni.colorMod[3] |= kColorModWAmbientIsEnvironBit;
}

bool TextMeshKeepsAtlasRGB(RndMesh* mesh, RndMat* mat, bool skinned) {
    // A game that says all its atlases keep colour in RGB (rb3-xenon: the Xbox
    // 360 font pages are drawn with the font's own material and sampled like
    // any texture) needs no per-mesh answer. Asked only for a text mesh.
    if (GameGlyphAtlasesKeepRGB()) return true;
    GameRenderHook* hook = GetGameRenderHook();
    if (!hook) return false;
    RndCam* cam = RndCam::Current();
    const char* camName = cam ? cam->Name() : nullptr;
    return hook->QueryDrawMaterialPolicy(mesh, mat, skinned, nullptr, camName).isColorIcon;
}

bool MeshDrawsAsGlyph(RndMesh* mesh, bool skinned) {
    if (!mesh) return false;
    // A game that marks its glyph pages is asked positively: only a marked
    // mesh is a glyph page (GameMarksTextGlyphMeshes: its render hook says so,
    // or it said so without one).
    if (GameMarksTextGlyphMeshes()) return IsMarkedTextGlyphMesh(mesh);
    // Otherwise infer it: RndText's pages are unnamed and never skinned.
    return !mesh->Name()[0] && !skinned;
}

bool MeshShadesAsText(RndMesh* mesh) {
    if (!mesh) return false;
    if (GameMarksTextGlyphMeshes()) return IsMarkedTextGlyphMesh(mesh);
    return !mesh->Name()[0];
}

// The overlay-phase material rules (GameRenderHook::UiUsesRetailMaterialTerms;
// gamma-space shading is the render shape's, rndshape::kGammaSpaceShading). The Xbox 360 DxRnd multiplies stored texel and
// colour values and writes them to an A8R8G8B8 target with no encode; the dc3
// shader's linear->sRGB output encode lifted every UI colour (a 0.32 purple
// drew as 0.60: washed-out move cards). The engine also forced UI and text to
// prelit, which dropped every UI environ: DC3's score digits are a lit font
// (Eagle-Book(numbers*).mat, prelit 0, use_environ 1) coloured by score.env's
// violet ambient and magenta score.lit, and drew as their white atlas. The
// same font is intensify 1 under a 0.5 font_alpha: retail doubles the texel's
// alpha with its colour, so the digits are opaque.
UiDrawTerms UiDrawTermsFor(bool frameInOverlay) {
    UiDrawTerms t;
    t.gammaShading = rndshape::kGammaSpaceShading;
    if (!frameInOverlay) return t;
    GameRenderHook* hook = GetGameRenderHook();
    if (!hook) return t;
    t.retailMaterialTerms = hook->UiUsesRetailMaterialTerms();
    return t;
}

bool MaterialShadesPrelit(bool matPrelit, bool isTextMesh, bool isOverlayPass,
                          bool isMultiplyBlend, bool simpleRender,
                          bool retailMaterialTerms) {
    if (matPrelit || simpleRender || isMultiplyBlend) return true;
    if (retailMaterialTerms) return false;
    return isTextMesh || isOverlayPass;
}

void MaterialShaderColor(const Hmx::Color& matColor, BaseMaterial::Blend blend, float out[4]) {
    const float rgbScale = blend == BaseMaterial::kPreMultAlpha ? matColor.alpha : 1.0f;
    out[0] = matColor.red * rgbScale;
    out[1] = matColor.green * rgbScale;
    out[2] = matColor.blue * rgbScale;
    out[3] = matColor.alpha;
}

bool BlendWeightsByAlpha(int blend) {
    return blend == BaseMaterial::kBlendSrcAlpha || blend == BaseMaterial::kBlendSrcAlphaAdd ||
           blend == BaseMaterial::kPreMultAlpha;
}

CutCoverage CutCoverageRule(bool alphaCut, int blend, int threshold, milo::LookProfile look,
                            bool shapeAlphaToCoverage) {
    if (!alphaCut) return CutCoverage::None;
    if (shapeAlphaToCoverage) return CutCoverage::AlphaToCoverage;
    if (look != milo::LookProfile::Enhanced || blend == BaseMaterial::kBlendDest)
        return CutCoverage::None;
    // A cut at 0 under a blend that weights by alpha has no hard edge: the
    // texel's alpha already fades it out (every glyph, the PreMultAlpha
    // fonts). Anywhere else the cut is a step -- from nothing to opaque (Src:
    // hair, crowd clothing) or to the threshold's opacity (SrcAlpha at 90:
    // palms) -- and the step is what gets anti-aliased.
    if (threshold <= 0 && BlendWeightsByAlpha(blend)) return CutCoverage::None;
    return CutCoverage::Sharpened;
}

CutCoverage MaterialCutCoverage(BaseMaterial* mat) {
    if (!mat) return CutCoverage::None;
    auto m = rndshape::Mat(mat);
    return CutCoverageRule(m->GetAlphaCut(), (int)m->GetBlend(), m->GetAlphaThreshold(),
                           milo::Look().profile, rndshape::kAlphaCutUsesCoverage);
}

float MaterialAlphaThreshold(bool alphaCut, int threshold) {
    if (!alphaCut) return 0.0f;
    const float ref = threshold / 255.0f;
    if (!rndshape::kAlphaTestGreater) return ref;
    // Retail's strict test (D3DCMP_GREATER): the shader discards `a < uniform`,
    // so the uniform is the next float above the reference, making the discard
    // `a <= ref` exactly -- threshold 0 still drops alpha-0 texels and keeps
    // them out of the depth buffer, as GREATER 0 does. FLT_MIN floor: the next
    // float above 0 is a denormal, which a GPU may flush to 0 (dropping
    // nothing). After the lighting lane's MaterialAlphaTestRef (np-gfx-hud
    // e75ea1a).
    return std::max(std::nextafter(ref, 2.0f), std::numeric_limits<float>::min());
}

float MaterialAlphaScale(bool intensify, bool retailMaterialTerms) {
    // UI phase: the retail terms. World: the DC3 shape's standard.ps rule
    // (rndshape::kIntensifyScalesAlpha); rb3-xenon and rb3 keep 1.
    return intensify && (retailMaterialTerms || rndshape::kIntensifyScalesAlpha) ? 2.0f : 1.0f;
}

static UiDrawTerms CurrentUiDrawTerms() {
    return UiDrawTermsFor(gWgpuRnd && gWgpuRnd->FrameInOverlay());
}

void ApplyLookSampling(SamplerDesc& desc, bool uiClass, const milo::LookSettings& look,
                       int startupBitmapMipLevels) {
    // np-look26 f: textures keep the level count of the look the process
    // started in (Tex_Wgpu, Look().bitmapMipLevels at upload). After a look
    // switch to a look that uploads fewer levels ({rnd native_look retail} in
    // a run started enhanced: whole chains uploaded, retail uploads 2), read
    // only the levels that look would have uploaded, so the inspection frame
    // has retail's cut and sharpness. A run that never switches gets no clamp
    // (LookSwitchTexLevels 0): retail, enhanced, rb3 and rb3-xenon sample
    // exactly as before. Limit: the reverse (a run started retail, switched to
    // enhanced) has only two levels to read and stays so; only a re-upload
    // could fix it.
    const int switchedLevels = milo::LookSwitchTexLevels(look, startupBitmapMipLevels);
    if (uiClass) {
        // The class rule first (enhanced: two levels, switched or not); a look
        // without one (retail) reads what it would have uploaded.
        if (look.uiMipLevels > 0) desc.lodMaxClamp = (float)(look.uiMipLevels - 1);
        else if (switchedLevels > 0) desc.lodMaxClamp = (float)(switchedLevels - 1);
    } else {
        desc.maxAnisotropy = look.maxAnisotropy;
        if (switchedLevels > 0) desc.lodMaxClamp = (float)(switchedLevels - 1);
    }
}

void ApplyLookSampling(SamplerDesc& desc, bool uiClass, const milo::LookSettings& look) {
    ApplyLookSampling(desc, uiClass, look, milo::StartupBitmapMipLevels());
}

bool MaterialDrawTakesLodBias(bool uiClass, bool lookTakesLodBias) {
    return !uiClass && lookTakesLodBias;
}

uint8_t MaterialDrawUiBias(bool uiClass, bool glyphPage, bool lookTakesUiLodBias) {
    if (!uiClass || !lookTakesUiLodBias) return 0;
    return glyphPage ? 1 : 2;
}

bool MaterialDrawSamplesAtOutputPixels(bool uiClass, bool toTextureTarget, float outputPixelScale) {
    return uiClass && !toTextureTarget && outputPixelScale > 1.0f;
}

MaterialParams BuildMaterialParams(RndMat* rawMat, bool isTextMesh) {
    return BuildMaterialParams(rawMat, isTextMesh, CurrentUiDrawTerms());
}

MaterialParams BuildMaterialParams(RndMat* rawMat, bool isTextMesh, const UiDrawTerms& uiTerms) {
    // DC3 BaseMaterial getters, whatever the rndobj shape (platform/rndshape/).
    auto mat = rndshape::Mat(rawMat);
    MaterialParams result{};
    MaterialUniforms& matUni = result.uniforms;
    uint32_t heuristics = 0;

    // --- Color + alpha ---
    BaseMaterial::Blend matBlend = mat->GetBlend();
    MaterialShaderColor(mat->GetColor(), matBlend, matUni.color);

    matUni.alphaThreshold = MaterialAlphaThreshold(mat->GetAlphaCut(), mat->GetAlphaThreshold());

    // --- Specular ---
    const Hmx::Color& spec = mat->GetSpecularRGB();
    float specPower = spec.alpha > 0.0f ? spec.alpha : 0.0f;
    matUni.specularColor[0] = spec.red;
    matUni.specularColor[1] = spec.green;
    matUni.specularColor[2] = spec.blue;
    matUni.specularColor[3] = 1.0f;
    matUni.specularPower = specPower;
    matUni.hasSpecularMap = mat->GetSpecularMap() ? 1.0f : 0.0f;

    // --- Emissive ---
    // Only applies when an emissive map texture exists.
    // Without a map, emissiveMultiplier defaults to 1.0 which would add
    // the full diffuse color as self-illumination (completely wrong)
    matUni.emissiveMultiplier = mat->GetEmissiveMap() ? mat->GetEmissiveMultiplier() : 0.0f;
    if (!mat->GetEmissiveMap()) heuristics |= kHeuristicEmissiveGuard;

    // --- Rim lighting ---
    const Hmx::Color& rim = mat->GetRimRGB();
    matUni.rimColor[0] = rim.red;
    matUni.rimColor[1] = rim.green;
    matUni.rimColor[2] = rim.blue;
    matUni.rimColor[3] = rim.alpha > 0.0f ? rim.alpha : 0.0f;
    matUni.rimLightUnder = mat->GetRimLightUnder() ? 1.0f : 0.0f;

    // --- Intensify ---
    matUni.intensify = mat->GetIntensify() ? 2.0f : 1.0f;
    // Retail scales the texel's alpha by intensify too (UiDrawTermsFor); the
    // shader scales rgb only, and alpha is a product, so the factor goes on
    // the material alpha.
    matUni.color[3] *= MaterialAlphaScale(mat->GetIntensify(), uiTerms.retailMaterialTerms);

    // --- Shader variation (skin, hair, etc.) ---
    // Verified: DC3 materials have correct shader_variation in binary data.
    // No name-based heuristic needed.
    matUni.shaderVariation = (float)mat->GetShaderVariation();

    // --- Second specular lobe (used by skin shader) ---
    const Hmx::Color& spec2 = mat->GetSpecular2RGB();
    matUni.specular2Color[0] = spec2.red;
    matUni.specular2Color[1] = spec2.green;
    matUni.specular2Color[2] = spec2.blue;
    matUni.specular2Color[3] = spec2.alpha > 0.0f ? spec2.alpha : 0.0f;

    // --- Diffuse texture ---
    RndTex* diffTex = mat->GetDiffuseTex();
    wgpu::TextureView diffuseTexView;
    if (diffTex) {
        diffTex->PresyncBitmap();
        diffuseTexView = GetGpuTexView(diffTex);
    }

    if (diffuseTexView) {
        matUni.useTexture = 1.0f;
    } else if (diffTex) {
        // Texture object exists but GPU upload failed (e.g., unsupported format,
        // render target without content). Show opaque black rather than letting the
        // material's potentially-white base color shine through.
        matUni.useTexture = 1.0f;
        diffuseTexView = gWgpuRnd->BlackTexView();
    } else if (IsScreenMaterial(mat->Name())) {
        // Venue TV/arcade screen materials whose diffuse texture is normally assigned
        // at runtime by the Kinect ScreenRecorder (video_recorder.srec). On native
        // there is no Kinect, so show opaque black (TV is off) instead of the
        // material's white base color.
        matUni.useTexture = 1.0f;
        diffuseTexView = gWgpuRnd->BlackTexView();
    } else {
        matUni.useTexture = 0.0f;
        diffuseTexView = gWgpuRnd->WhiteTexView();
    }

    // Sustain-tail fret colour from the game hook (DrawMaterialPolicy
    // tailForceColor / tailColor, RB3's B11). RB3's tail_<fret> materials share
    // one gem_tails atlas with a white base colour and pick the fret's strip by a
    // TexXfm U offset; with the generic rows some frets (orange) land on the
    // atlas's white strip and the tail draws as an opaque white bar. The RB3
    // binder (RB3MaterialBinder.cpp) applies this policy; this path did not, so
    // every game on this backend (rb3 desktop and web since rb3 24a21baf5) drew
    // white orange tails. Only a hook that names a tail colour changes anything.
    if (GameRenderHook* hook = GetGameRenderHook()) {
        const DrawMaterialPolicy pol =
            hook->QueryDrawMaterialPolicy(nullptr, rawMat, false, nullptr, nullptr);
        if (pol.tailForceColor) {
            matUni.color[0] = pol.tailColor[0];
            matUni.color[1] = pol.tailColor[1];
            matUni.color[2] = pol.tailColor[2];
            matUni.useTexture = 0.0f;
            diffuseTexView = gWgpuRnd->WhiteTexView();
        }
    }

    // --- Normal map and additional material properties ---
    matUni.deNormal = mat->GetDeNormal();
    matUni.hasNormalMap = mat->NormalMap() ? 1.0f : 0.0f;
    matUni.anisotropy = mat->GetAnisotropy();

    // --- Per-material fog ---
    BaseMaterial::Blend blend = mat->GetBlend();
    bool allowFog = mat->GetFog() &&
        blend != BaseMaterial::kBlendDest && blend != BaseMaterial::kBlendAdd &&
        blend != BaseMaterial::kBlendSubtract && blend != BaseMaterial::kBlendSrcAlphaAdd;
    matUni.materialFogEnabled = allowFog ? 1.0f : 0.0f;
    if (!allowFog && mat->GetFog()) heuristics |= kHeuristicFogBlendCheck;

    // Force prelit for HUD overlay meshes: the overlay pass has no guaranteed
    // environment/lighting, so skip 3D lighting calculations entirely.
    // On Xbox, HUD meshes render inline with the 3D scene using their own env,
    // but on native the overlay pass is a separate 1x (no MSAA) pass.
    bool isOverlayPass = gWgpuRnd && !gWgpuRnd->CurrentPassHasDepth();
    // Force prelit for multiply-blend materials (e.g., light-catcher overlays).
    // On Xbox, DTA scripts and the full lighting pipeline set the material color
    // to represent the desired light modulation factor. On native, without those
    // scripts, the material color stays white and the lighting system adds bright
    // illumination — causing multiply blend to brighten instead of modulate.
    // Forcing prelit makes the shader output baseColor directly: white material
    // color = multiply identity (no visible change), which is correct behavior
    // when the lighting scripts aren't driving the color.
    // NOT for DC3: no script drives the colour there. Rink_lightCatcher.mat is
    // white, lit by its own env (ambient 0.365 + a gobo spot), and the light
    // IS the modulation factor, so forcing it prelit removed the rink's floor
    // pool. See rndshape::kMultiplyBlendIsLit (RndShape_DC3.h).
    // An unlit material (rndshape::MatUnlit; RB3-Wii use_environ=0) already
    // skips lighting, and forcing prelit on top of it would pull in the raw
    // vertex colour, which an unlit Wii material never sees.
    // (MaterialShadesUnlit, the same rule applied under the UI terms only, was
    // retired in np-gfx-light round 3: MatUnlit is that rule for every DC3
    // draw, and no other consumer opted into the UI terms.)
    const bool unlit = rndshape::MatUnlit(mat);
    matUni.unlit = unlit ? 1.0f : 0.0f;
    matUni.gammaShading = uiTerms.gammaShading ? 1.0f : 0.0f;
    // The DC3 retail model lights Multiply materials as the image does
    // (rndshape::kMultiplyBlendIsLit): the heuristic above does not apply.
    bool isMultiplyBlend = (matBlend == BaseMaterial::kBlendMultiply) && !unlit &&
                           !rndshape::kMultiplyBlendIsLit;
    const bool uiLit = uiTerms.retailMaterialTerms;
    bool forcePrelit = IsSimpleRender() || (isOverlayPass && !uiLit) || isMultiplyBlend;
    if (isMultiplyBlend) heuristics |= kHeuristicMultiplyPrelit;
    if (isTextMesh) heuristics |= kHeuristicTextMeshDetect;
    matUni.prelit = MaterialShadesPrelit(mat->Prelit(), isTextMesh, isOverlayPass,
                                         isMultiplyBlend, IsSimpleRender(), uiLit)
        ? 1.0f : 0.0f;
    // 2 = prelit whose vertex colour is its ambient (rndshape::MatPrelitAmbient);
    // read only under the RB3 retail light model, any other path sees prelit.
    if (mat->Prelit() && !isTextMesh && !forcePrelit && rndshape::MatPrelitAmbient(mat))
        matUni.prelit = 2.0f;
    matUni.useAlphaAsRGB = isTextMesh ? 1.0f : 0.0f;
    if (isTextMesh) {
        heuristics |= kHeuristicTextAlphaAsRGB;
    }

    // --- Detail normal map ---
    matUni.normDetailTiling = mat->GetNormDetailTiling();
    matUni.normDetailStrength = mat->GetNormDetailStrength();
    matUni.hasNormDetailMap = mat->GetNormDetailMap() ? 1.0f : 0.0f;

    // --- TexGen mode and transform ---
    FillTexGen(mat, matUni);

    // --- Resolve all material texture views ---
    WgpuRnd::MaterialTexViews& texViews = result.texViews;
    texViews.diffuse = diffuseTexView;

    texViews.normal   = ResolveMap(mat->NormalMap(),      gWgpuRnd->FlatNormalTexView());
    texViews.specular = ResolveMap(mat->GetSpecularMap(), gWgpuRnd->WhiteTexView());

    texViews.emissive = ResolveMap(mat->GetEmissiveMap(), gWgpuRnd->BlackTexView());
    texViews.rim      = ResolveMap(mat->GetRimMap(),      gWgpuRnd->WhiteTexView());

    // Detail normal map
    texViews.normDetail = ResolveMap(mat->GetNormDetailMap(), gWgpuRnd->FlatNormalTexView());

    texViews.refractNormal = gWgpuRnd->FlatNormalTexView();
    const bool flipNormal = FillRetailTerms(mat, matUni, texViews);
    FillColorMod(mat, matUni);
    FillRefract(mat, matUni, texViews);
    FillScreenAligned(mat, matUni);
    FillFlipNormal(flipNormal, matUni);
    FillFadeOut(mat, matUni);
    FillAmbientSource(mat, matUni);

    // --- Environment cube map ---
    RndCubeTex* environMap = mat->GetEnvironMap();
    if (environMap) {
        wgpu::TextureView cubeView = GetGpuCubeTexView(environMap);
        texViews.environCube = cubeView ? cubeView : gWgpuRnd->BlackCubeTexView();
        matUni.environMapStrength = 1.0f;
        matUni.environMapFalloff = mat->GetEnvironMapFalloff() ? 1.0f : 0.0f;
        matUni.environMapSpecMask = mat->GetEnvironMapSpecMask() ? 1.0f : 0.0f;
    } else {
        texViews.environCube = gWgpuRnd->BlackCubeTexView();
        matUni.environMapStrength = 0.0f;
    }

    // --- Sampler descriptors ---
    SamplerDesc& sampDesc = result.samplerDesc;
    switch (mat->GetTexWrap()) {
    case kTexWrapClamp:
        sampDesc.addressU = wgpu::AddressMode::ClampToEdge;
        sampDesc.addressV = wgpu::AddressMode::ClampToEdge;
        break;
    case kTexWrapRepeat:
        sampDesc.addressU = wgpu::AddressMode::Repeat;
        sampDesc.addressV = wgpu::AddressMode::Repeat;
        break;
    case kTexWrapMirror:
        sampDesc.addressU = wgpu::AddressMode::MirrorRepeat;
        sampDesc.addressV = wgpu::AddressMode::MirrorRepeat;
        break;
    default:
        sampDesc.addressU = wgpu::AddressMode::ClampToEdge;
        sampDesc.addressV = wgpu::AddressMode::ClampToEdge;
        break;
    }

    // Map sampler -- always repeat for tiled texture maps, except where the
    // shape's material clamps its maps with its tex_wrap as it does its
    // diffuse (rndshape::kMapsFollowTexWrap; a detail normal or rim map,
    // which share this sampler, keeps it repeating).
    result.mapSamplerDesc.addressU = wgpu::AddressMode::Repeat;
    result.mapSamplerDesc.addressV = wgpu::AddressMode::Repeat;
    if (rndshape::kMapsFollowTexWrap && !mat->GetNormDetailMap() && !mat->GetRimMap()) {
        result.mapSamplerDesc.addressU = sampDesc.addressU;
        result.mapSamplerDesc.addressV = sampDesc.addressV;
    }

    // Look profile, per texture class (ApplyLookSampling).
    const bool uiClass = isTextMesh || isOverlayPass;
    ApplyLookSampling(sampDesc, uiClass, milo::Look());
    ApplyLookSampling(result.mapSamplerDesc, uiClass, milo::Look());

    result.heuristics = heuristics;
    return result;
}

MaterialParams BuildPassMaterialParams(BaseMaterial* rawNextPass) {
    return BuildPassMaterialParams(rawNextPass, CurrentUiDrawTerms());
}

MaterialParams BuildPassMaterialParams(BaseMaterial* rawNextPass, const UiDrawTerms& npUiTerms) {
    auto nextPass = rndshape::Mat(rawNextPass);
    MaterialParams result{};
    MaterialUniforms& npMatUni = result.uniforms;

    // --- Color ---
    MaterialShaderColor(nextPass->GetColor(), nextPass->GetBlend(), npMatUni.color);
    npMatUni.alphaThreshold = MaterialAlphaThreshold(nextPass->GetAlphaCut(), nextPass->GetAlphaThreshold());

    // --- Specular ---
    const Hmx::Color& nps = nextPass->GetSpecularRGB();
    float npSpecPower = nps.alpha > 0.0f ? nps.alpha : 0.0f;
    npMatUni.specularPower = npSpecPower;
    npMatUni.specularColor[0] = nps.red; npMatUni.specularColor[1] = nps.green;
    npMatUni.specularColor[2] = nps.blue; npMatUni.specularColor[3] = 1.0f;
    npMatUni.hasSpecularMap = nextPass->GetSpecularMap() ? 1.0f : 0.0f;

    // --- Other properties ---
    npMatUni.emissiveMultiplier = nextPass->GetEmissiveMap() ? nextPass->GetEmissiveMultiplier() : 0.0f;
    npMatUni.intensify = nextPass->GetIntensify() ? 2.0f : 1.0f;
    npMatUni.color[3] *= MaterialAlphaScale(nextPass->GetIntensify(), npUiTerms.retailMaterialTerms);
    npMatUni.deNormal = nextPass->GetDeNormal();
    npMatUni.hasNormalMap = nextPass->NormalMap() ? 1.0f : 0.0f;
    // Force prelit for multiply-blend passes (same rationale as primary material)
    const bool npUnlit = rndshape::MatUnlit(nextPass);
    npMatUni.unlit = npUnlit ? 1.0f : 0.0f;
    npMatUni.gammaShading = npUiTerms.gammaShading ? 1.0f : 0.0f;
    bool npMultiply = (nextPass->GetBlend() == BaseMaterial::kBlendMultiply) && !npUnlit &&
                      !rndshape::kMultiplyBlendIsLit;
    npMatUni.prelit = (nextPass->Prelit() || npMultiply) ? 1.0f : 0.0f;
    if (nextPass->Prelit() && !npMultiply && rndshape::MatPrelitAmbient(nextPass))
        npMatUni.prelit = 2.0f;
    FillTexGen(nextPass, npMatUni);
    npMatUni.shaderVariation = (float)nextPass->GetShaderVariation();

    // --- Resolve textures ---
    WgpuRnd::MaterialTexViews& npTexViews = result.texViews;

    // Diffuse: a NextPass usually carries its OWN texture (e.g. RB3's
    // billboard_texture.mat multiplies a shared 256x256 grime map over every
    // adboard poster), which no primary pass ever syncs. Without this the view
    // lookup fails and the "upload failed" branch below paints the pass black.
    // PresyncBitmap is idempotent for already-uploaded textures.
    RndTex* npDiffTex = nextPass->GetDiffuseTex();
    if (npDiffTex) npDiffTex->PresyncBitmap();
    wgpu::TextureView npDiffuse = npDiffTex ? GetGpuTexView(npDiffTex) : wgpu::TextureView{};
    if (npDiffuse) {
        npMatUni.useTexture = 1.0f;
        npTexViews.diffuse = npDiffuse;
    } else if (npDiffTex) {
        // Texture exists but upload failed — show black
        npMatUni.useTexture = 1.0f;
        npTexViews.diffuse = gWgpuRnd->BlackTexView();
    } else {
        npMatUni.useTexture = 0.0f;
        npTexViews.diffuse = gWgpuRnd->WhiteTexView();
    }

    npTexViews.normal     = ResolveMap(nextPass->NormalMap(),      gWgpuRnd->FlatNormalTexView());
    npTexViews.specular   = ResolveMap(nextPass->GetSpecularMap(), gWgpuRnd->WhiteTexView());
    npTexViews.emissive   = ResolveMap(nextPass->GetEmissiveMap(), gWgpuRnd->BlackTexView());
    npTexViews.rim        = ResolveMap(nextPass->GetRimMap(),      gWgpuRnd->WhiteTexView());
    npTexViews.environCube = gWgpuRnd->BlackCubeTexView();
    npTexViews.normDetail = ResolveMap(nextPass->GetNormDetailMap(), gWgpuRnd->FlatNormalTexView());
    npTexViews.refractNormal = gWgpuRnd->FlatNormalTexView();
    const bool npFlipNormal = FillRetailTerms(nextPass, npMatUni, npTexViews);
    FillColorMod(nextPass, npMatUni);
    FillRefract(nextPass, npMatUni, npTexViews);
    FillScreenAligned(nextPass, npMatUni);
    FillFlipNormal(npFlipNormal, npMatUni);
    FillFadeOut(nextPass, npMatUni);
    FillAmbientSource(nextPass, npMatUni);

    // Multi-pass materials don't set their own sampler -- caller reuses primary material's sampler
    result.heuristics = 0;
    return result;
}
