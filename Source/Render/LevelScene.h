#pragma once

#include "Game/Engine.h"
#include "Game/Level.h"
#include "Pg/Gaf.h"
#include "Pg/ResourceArchive.h"
#include "Render/Renderer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

inline constexpr int64_t SpriteDepthLayerCount = 4;
inline constexpr int64_t SpriteDepthLayerMask = SpriteDepthLayerCount - 1;
inline constexpr int64_t BodyDepthLayer = 0;
inline constexpr int64_t ShadowDepthLayer = 1;
inline constexpr int64_t MiddleDepthLayer = 2;
inline constexpr int64_t InGroundDepthLayer = 3;
inline constexpr int64_t ZShadowDepthOffset = 64;
inline constexpr std::string_view TankKind = "tank";
inline constexpr std::string_view TurretKind = "turret";
inline constexpr std::string_view GeneratorKind = "staticgen";
inline constexpr uint32_t FirstOccludingMapLayer = 2;

// Sprites of runtime FX objects belong to no placed object.
inline constexpr size_t NoObjectIndex = SIZE_MAX;

// ObjectDraw at 00431d60 truncates world + 0.5 before applying scroll and altitude.
constexpr int64_t SpriteCoordinate(const float World)
{
    return int64_t(double(World) + 0.5);
}
static_assert(SpriteCoordinate(2.49f) == 2);
static_assert(SpriteCoordinate(2.5f) == 3);
static_assert(SpriteCoordinate(-2.5f) == -2);

// ObjectDraw at 00431ae0 gives In-ground precedence over the Z-shadow depth bias.
constexpr int64_t SpriteDepth(const int64_t GroundY, const bool bShadow, const bool bInGround, const bool bZShadow)
{
    const bool bShiftDepth = !bShadow && !bInGround && bZShadow;
    const int64_t DepthY = bShiftDepth ? std::max(int64_t{ 0 }, GroundY - ZShadowDepthOffset) : GroundY;
    const int64_t Layer = bShadow || bShiftDepth ? ShadowDepthLayer : bInGround ? InGroundDepthLayer : BodyDepthLayer;
    return DepthY * SpriteDepthLayerCount + Layer;
}
static_assert(SpriteDepth(100, false, false, false) == 400);
static_assert(SpriteDepth(100, true, true, true) == 401);
static_assert(SpriteDepth(100, false, true, true) == 403);
static_assert(SpriteDepth(100, false, false, true) == 145);
static_assert(SpriteDepth(32, false, false, true) == 1);

// LevelCompositeSprites at 00420070 flushes all layer-3 ground decals before shadows and bodies.
constexpr bool SpriteDrawsBefore(const int64_t LeftDepth, const int64_t RightDepth)
{
    const bool bLeftGround = (LeftDepth & SpriteDepthLayerMask) == InGroundDepthLayer;
    const bool bRightGround = (RightDepth & SpriteDepthLayerMask) == InGroundDepthLayer;
    return bLeftGround != bRightGround ? bLeftGround : LeftDepth < RightDepth;
}
static_assert(SpriteDrawsBefore(SpriteDepth(2915, false, true, true), SpriteDepth(2903, true, false, false)));
static_assert(!SpriteDrawsBefore(SpriteDepth(2903, true, false, false), SpriteDepth(2915, false, true, true)));
static_assert(SpriteDrawsBefore(SpriteDepth(2903, false, false, false), SpriteDepth(2903, true, false, false)));

// ColorCombine at 0044f310 scales each diffuse channel by the other colour's through ColorModulate (0044e040), rounding down like it.
constexpr uint32_t ModulateColor(const uint32_t Color, const uint32_t By)
{
    constexpr uint32_t ChannelMask = 0xff;
    constexpr uint32_t ChannelBits = 8;
    uint32_t Result = 0;
    for (const uint32_t Shift : { 0u, ChannelBits, 2 * ChannelBits })
    {
        const uint32_t Channel = (Color >> Shift) & ChannelMask;
        const uint32_t Removed = ChannelMask - ((By >> Shift) & ChannelMask);
        Result |= (Channel - (((Removed + 1) * Channel) >> ChannelBits)) << Shift;
    }

    return Result;
}
static_assert(ModulateColor(0xd5d5d5, 0xffffff) == 0xd5d5d5);
static_assert(ModulateColor(0xffffff, 0x808080) == 0x808080);

struct FObjectSprite
{
    // Added to the bitmap as 0xRRGGBB.
    uint32_t Specular = 0;
    size_t SheetIndex = 0;
    size_t ObjectIndex = 0;
    bool bShadow = false;
    // A tank's turret top: the animation after its 24 body poses, one frame per top pose (ObjectDraw at 00431ae0, kind 0x20).
    bool bTop = false;
    // A Use-delta-packing lift or gate stores later frames as changes over the first, which ObjectDraw (00431ae0, FUN_00433710) draws underneath first.
    bool bDeltaBase = false;
    // A turret's fixed base: the animation after its 24 top poses, drawn under the top (ObjectDraw, kind 0x1e).
    bool bTurretBase = false;
    // A generator's working light, its Shadow-gaf's animation 1: played while it is closed for a birth and drawn above its body (ObjectDraw, kind 0x17).
    bool bGeneratorLight = false;
    Gaf::FAnimationFrame Frame;
    float X = 0.f;
    float Y = 0.f;
    int64_t Depth = 0;
    ESpriteBlend Blend = ESpriteBlend::Opaque;
    float Stretch = 1.f;
    uint32_t Diffuse = 0xffffff;
    // Below one, drawn blended by this alpha.
    float Alpha = 1.f;
    // Degrees clockwise about the sprite's position (DrawAnimationFrame's turn).
    float Rotation = 0.f;
};

struct FObjectSprites
{
    std::vector<FSpriteSheet> Sheets;
    std::vector<std::vector<Gaf::FAnimation>> Animations;
    std::vector<FObjectSprite> Sprites;
    std::unordered_map<std::string, size_t> SheetIndices;
};

// The port's co-op ring bands, Sacred's style, in the view's pixels: a flattened ring (half as tall as wide) between two radii, with a dark rim,
// a see-through dark track and a white fill, which the drawing tints. Each band comes as RingSteps + 1 frames, filled from none to all clockwise from the top,
// made RingScale times finer than the view so the scaled-up view keeps them smooth; premultiplied for SoftAlpha.
struct FRingBand
{
    float Inner = 0.f;
    float Outer = 0.f;
};

inline constexpr FRingBand EnergyRingBand{ .Inner = 27.f, .Outer = 29.5f };
inline constexpr FRingBand ShieldRingBand{ .Inner = 31.f, .Outer = 34.f };
inline constexpr uint32_t RingSteps = 32;
inline constexpr float RingScale = 3.f;
inline constexpr float RingFlatten = 0.5f;
inline constexpr float RingMargin = 2.f;
inline constexpr uint32_t RingFrameWidth = uint32_t(2.f * (ShieldRingBand.Outer + RingMargin) * RingScale);
inline constexpr uint32_t RingFrameHeight = uint32_t(2.f * (ShieldRingBand.Outer * RingFlatten + RingMargin) * RingScale);

// An actor's part of ObjectDraw (00431ae0): the walk it plays and the frames it last chose. Animation indices are 0-based into the GAF.
struct FActorAnimation
{
    // A walker's 24 or a spider's 4 walking animations, which only the object passes advance.
    std::vector<FAnimationPlayback> Walks;
    // Object +0x238: the pose a walker last walked in.
    int PreviousPose = 0;
    bool bInView = false;
    size_t BodyAnimation = 0;
    // 1-based; zero draws nothing.
    uint32_t BodyFrame = 0;
    size_t ShadowAnimation = 0;
    uint32_t ShadowFrame = 0;
};

// The looping animation a placed object other than an actor, a door or a turret plays: Water-Wave FX, items, things.
// Graphic-update-needed classes (the FX, thing, ammo and decor libraries) advance in EngineUpdateObjects (004406e0) every step wherever they are; the others in ObjectDraw (00431ae0) while in the view's cells, in the update pass and again in the draw pass.
struct FPlacedAnimation
{
    size_t ObjectIndex = 0;
    size_t SheetIndex = 0;
    size_t Animation = 0;
    bool bGraphicUpdate = false;
    // A generator's light, which an open generator hides and rewinds to its first frame.
    bool bGeneratorLight = false;
    bool bHidden = false;
    FAnimationPlayback Playback;
};

struct FMapBox
{
    // Where the map lies in the view.
    float Left = 0.f;
    float Top = 0.f;
    float Width = 0.f;
    float Height = 0.f;
    // The part of the level it shows, in world pixels.
    float WorldLeft = 0.f;
    float WorldTop = 0.f;
    float WorldWidth = 0.f;
    float WorldHeight = 0.f;
};

struct FSpriteScale
{
    float X = 1.f;
    float Y = 1.f;
};

float BodyLift(const FLevelObject& Object, bool bShadow);
uint32_t AnimationFrameAt(const Gaf::FAnimation& Animation, uint32_t Age);
std::vector<std::vector<uint32_t>> MakeRingFrames(FRingBand Band);
std::optional<size_t> FindOrLoadSheet(FObjectSprites& Sprites, FResourceArchive& Archive, FRenderer& Renderer, const std::string& Path);

std::optional<FActorAnimation> CreateActorAnimation(const FObjectBody& Body, const FLevel& Level, const FObjectSprites& Sprites);
std::vector<std::optional<FActorAnimation>> CreateActorAnimations(std::span<const FObjectBody> Bodies, const FLevel& Level, const FObjectSprites& Sprites);

std::optional<FPlacedAnimation> PlacedAnimationFor(const FObjectSprite& Sprite, const FObjectSprites& Sprites, const FLevel& Level,
    std::span<const std::optional<FActorAnimation>> Actors);
std::vector<FPlacedAnimation> CreatePlacedAnimations(const FObjectSprites& Sprites, const FLevel& Level, std::span<const std::optional<FActorAnimation>> Actors);
void SyncGeneratorLights(std::vector<FPlacedAnimation>& Animations, const FObjectSprites& Sprites, std::span<const FObjectBody> Bodies);
void StepPlacedAnimations(std::vector<FPlacedAnimation>& Animations, const FObjectSprites& Sprites, const FLevel& Level, FViewCells View, int32_t StepMilliseconds,
    bool bDrawPass);

void AnimateActors(std::vector<std::optional<FActorAnimation>>& Actors, std::span<FObjectBody> Bodies, const FLevel& Level, const FObjectSprites& Sprites,
    FViewCells View, int32_t StepMilliseconds);
FViewCells ViewCellsAround(int CameraX, int CameraY, int ViewWidth, const FLevel& Level);
void StepDecorAnimations(std::vector<FDecorAnimation>& DecorAnimations, const FObjectSprites& Sprites, FViewCells View, uint32_t Clock, int32_t StepMilliseconds);
void AddDecorSprites(std::vector<FObjectSprite>& Out, std::span<const FDecorAnimation> DecorAnimations, const FObjectSprites& Sprites, FViewCells View);

FMapBox LevelMapBox(const FLevel& Level, float ViewWidth);
Gaf::FFrame RenderLevelMap(const FLevel& Level, const FMapBox& Box);
FSpriteScale FrameScale(const Gaf::FAnimationFrame& Frame, float Stretch);

std::expected<void, std::string> AddObjectSprites(FObjectSprites& Result, FResourceArchive& Archive, FRenderer& Renderer, const FLevel& Level, size_t ObjectIndex);
std::expected<FObjectSprites, std::string> CreateObjectSprites(FResourceArchive& Archive, FRenderer& Renderer, const FLevel& Level);
void UpdateObjectSprites(FObjectSprites& Sprites, const FLevel& Level, const std::vector<std::optional<FActorAnimation>>& Actors, std::span<const FDoor> Doors,
    std::span<const FPlacedAnimation> PlacedAnimations);
