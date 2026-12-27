#include "Render/LevelScene.h"

#include "Game/Audio.h"
#include "Game/Verify.h"
#include "Pg/Sound.h"
#include "Platform/Window.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <numbers>
#include <ranges>
#include <thread>
#include <utility>

namespace
{
// Animation indices AnimInitializeGraphics (00417b30) starts at fixed positions rather than from the class's GAF-index.
constexpr size_t CopRotAnimation = 24;
constexpr size_t SpiderRotAnimation = 4;
// A spider walks only at every sixth of its 24 poses: the four diagonals.
constexpr int SpiderPosesPerWalk = 6;

const std::vector<Gaf::FAnimation>* FindAnimations(const FObjectSprites& Sprites, const std::string& Path)
{
    const auto Sheet = Sprites.SheetIndices.find(Path);
    return Sheet == Sprites.SheetIndices.end() ? nullptr : &Sprites.Animations[Sheet->second];
}
}

// ObjectDraw at 00431ae0 draws a walker's body (kind 0x19) 32 pixels above its other sprites.
float BodyLift(const FLevelObject& Object, const bool bShadow)
{
    constexpr float WalkerLift = 32.f;
    return !bShadow && Object.SubType == "walker" ? WalkerLift : 0.f;
}

// The 1-based frame UpdateAnimation (0045e7e0) shows Age milliseconds after StartAnimation, without the frames' sounds; an animation that does not loop holds its last frame.
uint32_t AnimationFrameAt(const Gaf::FAnimation& Animation, const uint32_t Age)
{
    constexpr uint32_t LoopFlag = 2;
    const uint32_t Count = uint32_t(Animation.Frames.size());
    const bool bLoop = (Animation.Flags & LoopFlag) != 0;
    const uint32_t LoopStart = Animation.LoopStart >= 1 && Animation.LoopStart <= Count ? Animation.LoopStart : 1;
    int64_t Left = Age;
    uint32_t Frame = 1;
    // A pass over every frame without any time spent stops on the frame reached.
    for (uint32_t Steps = 0; Count != 0 && Steps <= Count; ++Steps)
    {
        const int64_t Duration = int64_t(Animation.Frames[Frame - 1].Duration) * AnimationPeriodMilliseconds;
        if (Left < Duration)
        {
            return Frame;
        }

        Left -= Duration;
        Steps = Duration > 0 ? 0 : Steps;
        if (++Frame > Count)
        {
            if (!bLoop)
            {
                return Count;
            }

            Frame = LoopStart;
        }
    }

    return Count == 0 ? 0 : Frame;
}

std::vector<std::vector<uint32_t>> MakeRingFrames(const FRingBand Band)
{
    constexpr float RimWidth = 0.5f;
    constexpr float FillAlpha = 0.85f;
    constexpr float TrackAlpha = 0.2f;
    constexpr float RimAlpha = 0.35f;
    constexpr float FullTurn = 2.f * std::numbers::pi_v<float>;
    constexpr float ChannelMax = 255.f;
    // One texel of the frame, in the view's pixels: how wide every edge is smoothed.
    constexpr float Smooth = 1.f / RingScale;
    const auto Inside = [](const float Radius, const float Low, const float High)
    { return std::clamp((Radius - Low) / Smooth + 0.5f, 0.f, 1.f) * std::clamp((High - Radius) / Smooth + 0.5f, 0.f, 1.f); };
    std::vector<std::vector<uint32_t>> Frames;
    for (uint32_t Step = 0; Step <= RingSteps; ++Step)
    {
        const float Share = float(Step) / float(RingSteps);
        std::vector<uint32_t>& Pixels = Frames.emplace_back(size_t{ RingFrameWidth } * RingFrameHeight);
        for (uint32_t Y = 0; Y < RingFrameHeight; ++Y)
        {
            for (uint32_t X = 0; X < RingFrameWidth; ++X)
            {
                const float Across = (float(X) + 0.5f - float(RingFrameWidth) * 0.5f) / RingScale;
                const float Down = (float(Y) + 0.5f - float(RingFrameHeight) * 0.5f) / RingScale / RingFlatten;
                const float Radius = std::hypot(Across, Down);
                const float Whole = Inside(Radius, Band.Inner, Band.Outer);
                const float Track = Inside(Radius, Band.Inner + RimWidth, Band.Outer - RimWidth);
                // How far round from the top, clockwise on the screen, and how much of the texel lies before the fill's end.
                const float Turn = std::fmod(std::atan2(Across, -Down) / FullTurn + 1.f, 1.f);
                const float Filled = Share <= 0.f ? 0.f : std::clamp((Share - Turn) * FullTurn * Radius / Smooth + 0.5f, 0.f, 1.f);
                const float Fill = Track * Filled * FillAlpha;
                const float Alpha = Fill + Track * (1.f - Filled) * TrackAlpha + (Whole - Track) * RimAlpha;
                const uint32_t White = uint32_t(std::lround(Fill * ChannelMax));
                Pixels[size_t{ Y } * RingFrameWidth + X] = White | White << 8 | White << 16 | uint32_t(std::lround(std::clamp(Alpha, 0.f, 1.f) * ChannelMax)) << 24;
            }
        }
    }

    return Frames;
}

// Loads a GAF's sheet once and returns its index.
std::optional<size_t> FindOrLoadSheet(FObjectSprites& Sprites, FResourceArchive& Archive, FRenderer& Renderer, const std::string& Path)
{
    auto [Sheet, bInserted] = Sprites.SheetIndices.try_emplace(Path, Sprites.Sheets.size());
    if (bInserted)
    {
        std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, Path);
        if (!Gaf)
        {
            Sprites.SheetIndices.erase(Sheet);
            return std::nullopt;
        }

        Sprites.Sheets.push_back(Renderer.CreateSpriteSheet(Gaf->Bitmaps));
        Sprites.Animations.push_back(std::move(Gaf->Animations));
    }

    return Sheet->second;
}

std::optional<FActorAnimation> CreateActorAnimation(const FObjectBody& Body, const FLevel& Level, const FObjectSprites& Sprites)
{
    const FLevelObject& Object = Level.Objects[Body.ObjectIndex];
    const std::vector<Gaf::FAnimation>* const Animations = FindAnimations(Sprites, Object.GafPath);
    if (!Body.Actor || !Animations || Object.GafIndex < 1)
    {
        return std::nullopt;
    }

    FActorAnimation Actor{ .PreviousPose = Body.State.Pose };
    const size_t WalkCount = Object.SubType == "walker" ? size_t(ObjectDirectionCount) : Object.SubType == "spider" ? size_t(FourWayDirectionCount) : 0;
    for (size_t Walk = 0; Walk < WalkCount && size_t(Object.GafIndex - 1) + Walk < Animations->size(); ++Walk)
    {
        Actor.Walks.push_back(StartAnimation((*Animations)[size_t(Object.GafIndex - 1) + Walk]));
    }

    return Actor;
}

std::vector<std::optional<FActorAnimation>> CreateActorAnimations(const std::span<const FObjectBody> Bodies, const FLevel& Level, const FObjectSprites& Sprites)
{
    std::vector<std::optional<FActorAnimation>> Result(Level.Objects.size());
    for (const FObjectBody& Body : Bodies)
    {
        Result[Body.ObjectIndex] = CreateActorAnimation(Body, Level, Sprites);
    }

    return Result;
}

std::optional<FPlacedAnimation> PlacedAnimationFor(const FObjectSprite& Sprite, const FObjectSprites& Sprites, const FLevel& Level,
    const std::span<const std::optional<FActorAnimation>> Actors)
{
    constexpr uint32_t LoopFlag = 2;
    const FLevelObject& Object = Level.Objects[Sprite.ObjectIndex];
    // A generator's light plays from its first animation whatever its length; its body holds its first frame.
    if (Sprite.bGeneratorLight)
    {
        const Gaf::FAnimation& Light = Sprites.Animations[Sprite.SheetIndex].front();
        return FPlacedAnimation{ .ObjectIndex = Sprite.ObjectIndex, .SheetIndex = Sprite.SheetIndex, .bGeneratorLight = true, .Playback = StartAnimation(Light) };
    }

    if (Sprite.bShadow || Sprite.bTop || Sprite.bTurretBase || Sprite.bDeltaBase || Actors[Sprite.ObjectIndex] || Object.SubType == "lift" || Object.SubType == "gate" ||
        Object.SubType == TurretKind || Object.SubType == "vyruz" || Object.SubType == GeneratorKind)
    {
        return std::nullopt;
    }

    const size_t Index = ObjectAnimationIndex(Object, false);
    const Gaf::FAnimation& Animation = Sprites.Animations[Sprite.SheetIndex][Index];
    if (Animation.Frames.size() <= 1 || (Animation.Flags & LoopFlag) == 0)
    {
        return std::nullopt;
    }

    return FPlacedAnimation{
        .ObjectIndex = Sprite.ObjectIndex,
        .SheetIndex = Sprite.SheetIndex,
        .Animation = Index,
        .bGraphicUpdate = ParseLevelFloat(Object.Properties.Find("Graphic-update-needed")).value_or(0.f) != 0.f,
        .Playback = StartAnimation(Animation),
    };
}

std::vector<FPlacedAnimation> CreatePlacedAnimations(const FObjectSprites& Sprites, const FLevel& Level, const std::span<const std::optional<FActorAnimation>> Actors)
{
    std::vector<FPlacedAnimation> Result;
    for (const FObjectSprite& Sprite : Sprites.Sprites)
    {
        if (std::optional<FPlacedAnimation> Placed = PlacedAnimationFor(Sprite, Sprites, Level, Actors))
        {
            Result.push_back(std::move(*Placed));
        }
    }

    return Result;
}

// ObjectDraw for a generator (kind 0x17): while it stands open (passable, object +0x5c bit 1) its light is hidden and set back to its first frame.
void SyncGeneratorLights(std::vector<FPlacedAnimation>& Animations, const FObjectSprites& Sprites, const std::span<const FObjectBody> Bodies)
{
    for (FPlacedAnimation& Placed : Animations)
    {
        const auto Body = Placed.bGeneratorLight ? std::ranges::find(Bodies, Placed.ObjectIndex, &FObjectBody::ObjectIndex) : Bodies.end();
        if (Body == Bodies.end())
        {
            continue;
        }

        Placed.bHidden = Body->bPassable;
        if (Placed.bHidden)
        {
            Placed.Playback = StartAnimation(Sprites.Animations[Placed.SheetIndex].front());
        }
    }
}

void StepPlacedAnimations(std::vector<FPlacedAnimation>& Animations, const FObjectSprites& Sprites, const FLevel& Level, const FViewCells View, const int32_t StepMilliseconds,
    const bool bDrawPass)
{
    for (FPlacedAnimation& Placed : Animations)
    {
        const FLevelObject& Object = Level.Objects[Placed.ObjectIndex];
        const bool bSteps = Placed.bGraphicUpdate ? !bDrawPass : View.Contains({ .X = Object.X, .Y = Object.Y });
        if (bSteps && !Object.bRemoved && !Placed.bHidden)
        {
            const FSoundEmitter Emitter = MakeSoundEmitter(Object.Properties.Find("Sample-channel-range"), Object.Properties.Find("Sample-channel-priority"), Object.X, Object.Y,
                Object.Altitude);
            UpdateAnimation(Placed.Playback, Sprites.Animations[Placed.SheetIndex][Placed.Animation], StepMilliseconds, &Emitter);
        }
    }
}

// The actor kinds of ObjectDraw (00431ae0), which runs for every object in the view's cells once per step in the update pass and again in the frame's draw pass; both advance walks by the step.
// Cops, jeeps, tanks and helis show their pose as a frame of a fixed animation; jeep and tank animations have a single looping frame, so playing them changes nothing.
void AnimateActors(std::vector<std::optional<FActorAnimation>>& Actors, const std::span<FObjectBody> Bodies, const FLevel& Level, const FObjectSprites& Sprites,
    const FViewCells View, const int32_t StepMilliseconds)
{
    for (std::optional<FActorAnimation>& Actor : Actors)
    {
        if (Actor.has_value())
        {
            Actor.value().bInView = false;
        }
    }

    for (FObjectBody& Body : Bodies)
    {
        std::optional<FActorAnimation>& Actor = Actors[Body.ObjectIndex];
        const FLevelObject& Object = Level.Objects[Body.ObjectIndex];
        const std::vector<Gaf::FAnimation>* const Animations = FindAnimations(Sprites, Object.GafPath);
        if (!Actor || !Body.Actor || !Animations || Object.bRemoved || Body.State.Pose < 1 || !View.Contains(Body.State.Position))
        {
            continue;
        }

        const int Pose = Body.State.Pose;
        const size_t Base = size_t(Object.GafIndex - 1);
        const bool bForward = Body.Actor->Command.Thrust == EPlayerThrust::Forward;
        Actor->bInView = true;
        Actor->ShadowAnimation = size_t(std::max(Object.ShadowIndex - 1, 0));
        Actor->ShadowFrame = uint32_t(Pose);
        Actor->BodyFrame = uint32_t(Pose);
        // ObjectDraw draws a burner (kind 0x1a) like a cop: its lean animations exist only for the player, so it always shows the rot animation.
        if (Object.SubType == "cop" || Object.SubType == "burner")
        {
            Actor->BodyAnimation = CopRotAnimation;
        }
        else if (Object.SubType == "thing")
        {
            // A moving thing keeps its one animation (ObjectDraw's thing case picks one per direction, and the Particle-of-Death has a single one).
            Actor->BodyAnimation = Base;
            Actor->BodyFrame = 1;
        }
        else if (Object.SubType == "jeep" || Object.SubType == "roller" || Object.SubType == TankKind)
        {
            Actor->BodyAnimation = (Object.SubType == TankKind ? 0 : Base) + size_t(Pose - 1);
            Actor->BodyFrame = 1;
        }
        else if (Object.SubType == "heli")
        {
            Actor->BodyAnimation = Base + size_t(SelectHeliTilt(*Body.Actor, Body.State.SpeedMagnitude));
        }
        else if (Object.SubType == "walker" && size_t(Pose) <= Actor->Walks.size())
        {
            // A new pose carries the walk on from the frame the previous pose's walk had reached.
            const bool bTurned = Pose != Actor->PreviousPose;
            FAnimationPlayback& Walk = Actor->Walks[size_t(Pose - 1)];
            const Gaf::FAnimation& Animation = (*Animations)[Base + size_t(Pose - 1)];
            if (bTurned)
            {
                const bool bHadWalk = Actor->PreviousPose >= 1 && size_t(Actor->PreviousPose) <= Actor->Walks.size();
                const FAnimationPlayback Previous = bHadWalk ? Actor->Walks[size_t(Actor->PreviousPose - 1)] : Walk;
                ShowFrame(Walk, Animation, Previous.bEnded ? 0 : Previous.Frame);
                Actor->PreviousPose = Pose;
            }

            if (bForward || bTurned)
            {
                UpdateAnimation(Walk, Animation, StepMilliseconds);
            }

            Actor->BodyAnimation = Base + size_t(Pose - 1);
            Actor->BodyFrame = Walk.bEnded ? 0 : Walk.Frame;
            Actor->ShadowFrame = 1;
        }
        else if (Object.SubType == "spider" && size_t((Pose - 1) / SpiderPosesPerWalk) < Actor->Walks.size())
        {
            // Between diagonals, or standing on one, a spider shows its turning pose and its walk restarts.
            const size_t Diagonal = size_t((Pose - 1) / SpiderPosesPerWalk);
            FAnimationPlayback& Walk = Actor->Walks[Diagonal];
            const Gaf::FAnimation& Animation = (*Animations)[Base + Diagonal];
            Actor->ShadowAnimation += Diagonal;
            Actor->ShadowFrame = 1;
            if ((Pose - 1) % SpiderPosesPerWalk == 0 && bForward)
            {
                UpdateAnimation(Walk, Animation, StepMilliseconds);
                Actor->BodyAnimation = Base + Diagonal;
                Actor->BodyFrame = Walk.bEnded ? 0 : Walk.Frame;
            }
            else
            {
                ShowFrame(Walk, Animation, 1);
                Actor->BodyAnimation = SpiderRotAnimation;
            }
        }
    }
}

// EngineVisitViewObjects at 00433b30 visits from one column left of the view and two rows above it, to three columns and five rows past its size (13 by 20 at 640x480), clamped to the grid.
FViewCells ViewCellsAround(const int CameraX, const int CameraY, const int ViewWidth, const FLevel& Level)
{
    constexpr int ExtraColumns = 3;
    constexpr int ExtraRows = 5;
    constexpr int LeadingColumns = 1;
    constexpr int LeadingRows = 2;
    const int Left = std::max(CameraX / int(BlockWidth) - LeadingColumns, 0);
    const int Top = std::max(CameraY / int(BlockHeight) - LeadingRows, 0);
    return {
        .Left = Left,
        .Top = Top,
        .Right = std::min(Left + ViewWidth / int(BlockWidth) + ExtraColumns, int(Level.GridWidth)),
        .Bottom = std::min(Top + int(ScreenHeight) / int(BlockHeight) + ExtraRows, int(Level.GridHeight)),
    };
}

// EngineVisitViewObjects (00433b30) steps the map animations in the view's cells in its update pass, each once the clock has passed its start time, playing their sounds from the cell on any channel at priority 0x3f (AnimStampSoundChannels from ObjectInitialize).
// Low details (Video Details) leave them out.
void StepDecorAnimations(std::vector<FDecorAnimation>& DecorAnimations, const FObjectSprites& Sprites, const FViewCells View, const uint32_t Clock, const int32_t StepMilliseconds)
{
    constexpr uint32_t DecorSoundPriority = 0x3f;
    for (FDecorAnimation& Decor : DecorAnimations)
    {
        const auto Sheet = Sprites.SheetIndices.find(Decor.GafPath);
        if (Decor.StartMilliseconds >= Clock || Sheet == Sprites.SheetIndices.end() || !View.Contains({ .X = Decor.X, .Y = Decor.Y }))
        {
            continue;
        }

        const FSoundEmitter Emitter{ .X = Decor.X, .Y = Decor.Y, .ChannelMask = Sound::FMixer::AllChannels, .Priority = DecorSoundPriority };
        UpdateAnimation(Decor.Playback, Sprites.Animations[Sheet->second][Decor.Animation], StepMilliseconds, &Emitter);
    }
}

// The draw pass of EngineVisitViewObjects draws each map animation's frame at its cell in the middle sprite layer, its depth biased by its terrain type.
void AddDecorSprites(std::vector<FObjectSprite>& Out, const std::span<const FDecorAnimation> DecorAnimations, const FObjectSprites& Sprites, const FViewCells View)
{
    for (const FDecorAnimation& Decor : DecorAnimations)
    {
        const auto Sheet = Sprites.SheetIndices.find(Decor.GafPath);
        if (Sheet == Sprites.SheetIndices.end() || !View.Contains({ .X = Decor.X, .Y = Decor.Y }))
        {
            continue;
        }

        const Gaf::FAnimation& Animation = Sprites.Animations[Sheet->second][Decor.Animation];
        if (Decor.Playback.bEnded || Decor.Playback.Frame == 0 || Decor.Playback.Frame > Animation.Frames.size())
        {
            continue;
        }

        const Gaf::FAnimationFrame& Frame = Animation.Frames[Decor.Playback.Frame - 1];
        Out.push_back({
            .SheetIndex = Sheet->second,
            .ObjectIndex = NoObjectIndex,
            .Frame = Frame,
            .X = Decor.X,
            .Y = Decor.Y,
            .Depth = (int64_t(Decor.Y) + Decor.DepthBias) * SpriteDepthLayerCount + MiddleDepthLayer,
            .Blend = FrameBlend(Frame),
        });
    }
}

// The port's map shows the cells that hold blocks, in the level's shape, as large as fits the view inside a margin and centred, where the original stretches the whole grid over the screen.
FMapBox LevelMapBox(const FLevel& Level, const float ViewWidth)
{
    const size_t CellCount = size_t(Level.GridWidth) * Level.GridHeight;
    uint32_t Left = Level.GridWidth;
    uint32_t Top = Level.GridHeight;
    uint32_t Right = 0;
    uint32_t Bottom = 0;
    for (size_t Cell = 0; Cell < CellCount; ++Cell)
    {
        for (uint32_t Layer = 0; Layer < Level.LayerCount; ++Layer)
        {
            const size_t Index = size_t(Layer) * CellCount + Cell;
            if (Index < Level.Map.size() && Level.Map[Index] != 0 && Level.Map[Index] <= Level.Blocks.size())
            {
                const uint32_t X = uint32_t(Cell % Level.GridWidth);
                const uint32_t Y = uint32_t(Cell / Level.GridWidth);
                Left = std::min(Left, X);
                Top = std::min(Top, Y);
                Right = std::max(Right, X + 1);
                Bottom = std::max(Bottom, Y + 1);
                break;
            }
        }
    }

    if (Right <= Left || Bottom <= Top)
    {
        return {};
    }

    constexpr float Margin = 40.f;
    FMapBox Box{
        .WorldLeft = float(Left * BlockWidth),
        .WorldTop = float(Top * BlockHeight),
        .WorldWidth = float((Right - Left) * BlockWidth),
        .WorldHeight = float((Bottom - Top) * BlockHeight),
    };

    const float Scale = std::min((ViewWidth - 2.f * Margin) / Box.WorldWidth, (ScreenHeight - 2.f * Margin) / Box.WorldHeight);
    Box.Width = std::floor(Box.WorldWidth * Scale);
    Box.Height = std::floor(Box.WorldHeight * Scale);
    Box.Left = std::floor((ViewWidth - Box.Width) / 2.f);
    Box.Top = std::floor((ScreenHeight - Box.Height) / 2.f);
    return Box;
}

// The map's picture (MapToggle at 00436460 with GobRenderMap at 0046b120): every MAP_ layer from the first, each block stretched into its cell's share of a screen-sized bitmap, which starts black; pixels left at 0x800 are transparent.
// The port's starts transparent instead, so the map lies over the blurred game. ponytail: point-samples the level instead of stretching block by block, so cell edges may round a pixel differently.
Gaf::FFrame RenderLevelMap(const FLevel& Level, const FMapBox& Box)
{
    constexpr uint16_t MapColorKey = 0x800;
    const uint32_t Width = uint32_t(Box.Width);
    const uint32_t Height = uint32_t(Box.Height);
    Gaf::FFrame Map{ .Width = Width, .Height = Height, .ColorKey = MapColorKey, .Pixels = std::vector<uint16_t>(size_t(Width) * Height, MapColorKey) };
    const uint64_t MapLeft = uint64_t(Box.WorldLeft);
    const uint64_t MapTop = uint64_t(Box.WorldTop);
    const uint64_t MapWidth = uint64_t(Box.WorldWidth);
    const uint64_t MapHeight = uint64_t(Box.WorldHeight);
    if (MapWidth == 0 || MapHeight == 0 || Width == 0 || Height == 0)
    {
        return Map;
    }

    for (uint32_t Y = 0; Y < Height; ++Y)
    {
        const uint64_t WorldY = MapTop + Y * MapHeight / Height;
        for (uint32_t X = 0; X < Width; ++X)
        {
            const uint64_t WorldX = MapLeft + X * MapWidth / Width;
            const size_t Cell = size_t(WorldY / BlockHeight) * Level.GridWidth + size_t(WorldX / BlockWidth);
            for (uint32_t Layer = 0; Layer < Level.LayerCount; ++Layer)
            {
                const uint32_t Block = Level.Map[size_t(Layer) * Level.GridWidth * Level.GridHeight + Cell];
                if (Block == 0 || Block > Level.Blocks.size())
                {
                    continue;
                }

                const Gaf::FFrame& Bitmap = Level.Blocks[Block - 1];
                const int64_t PixelX = int64_t(WorldX % BlockWidth) - Bitmap.TrimX;
                const int64_t PixelY = int64_t(WorldY % BlockHeight) - Bitmap.TrimY;
                if (PixelX < 0 || PixelY < 0 || PixelX >= int64_t(Bitmap.Width) || PixelY >= int64_t(Bitmap.Height))
                {
                    continue;
                }

                const uint16_t Pixel = Bitmap.Pixels[size_t(PixelY) * Bitmap.Width + size_t(PixelX)];
                if (Pixel != Bitmap.ColorKey)
                {
                    Map.Pixels[size_t(Y) * Width + X] = Pixel;
                }
            }
        }
    }

    return Map;
}

// DrawAnimationFrame at 0045eab0: frame event flags 0x40 (X), 0x80 (Y) or 0x100 (both) scale the stretch by the event value in percent.
FSpriteScale FrameScale(const Gaf::FAnimationFrame& Frame, const float Stretch)
{
    constexpr uint32_t ScaleXFlags = 0x140;
    constexpr uint32_t ScaleYFlags = 0x180;
    constexpr float PercentToRatio = 0.01f;
    const auto Scale = [&](const uint32_t Flags)
    {
        return (Frame.EventFlags & Flags) != 0 ? float(double(Frame.EventValue) * Stretch * PercentToRatio) : Stretch;
    };

    return { .X = Scale(ScaleXFlags), .Y = Scale(ScaleYFlags) };
}

// shortcut: initial poses only, use the behaviour update for animation state changes and attachments.
// The sprites of one object, appended unsorted.
std::expected<void, std::string> AddObjectSprites(FObjectSprites& Result, FResourceArchive& Archive, FRenderer& Renderer, const FLevel& Level, const size_t ObjectIndex)
{
    {
        const FLevelObject& Object = Level.Objects[ObjectIndex];
        for (const bool bShadow : { true, false })
        {
            const std::string& Path = bShadow ? Object.ShadowGafPath : Object.GafPath;
            const int BaseIndex = bShadow ? Object.ShadowIndex : Object.GafIndex;
            if (Path.empty() || BaseIndex == 0)
            {
                continue;
            }

            const std::optional<size_t> SheetIndex = FindOrLoadSheet(Result, Archive, Renderer, Path);
            if (!SheetIndex)
            {
                return std::unexpected("Cannot decode object GAF " + Path);
            }

            const auto& GafAnimations = Result.Animations[*SheetIndex];
            const size_t Index = ObjectAnimationIndex(Object, bShadow);
            if (size_t(BaseIndex - 1) + ObjectPoseCount(Object, bShadow) > GafAnimations.size())
            {
                if (GafAnimations.empty() && Result.Sheets[*SheetIndex].Frames.empty())
                {
                    continue;
                }

                return std::unexpected("Invalid animation index for " + Object.ClassName + " in " + Path);
            }

            for (int Pose = 0; Pose < ObjectPoseCount(Object, bShadow); ++Pose)
            {
                for (const Gaf::FAnimationFrame& Frame : GafAnimations[size_t(BaseIndex - 1 + Pose)].Frames)
                {
                    if (Frame.BitmapIndex != 0 && !IsSupportedDrawMode(Frame.DrawFlags))
                    {
                        return std::unexpected("Unsupported sprite blend for " + Object.ClassName + " in " + Path);
                    }
                }
            }

            const Gaf::FAnimation& Animation = GafAnimations[Index];
            if (Animation.Frames.empty() || Animation.Frames.front().BitmapIndex == 0)
            {
                continue;
            }

            const uint32_t DrawMode = Animation.Frames.front().DrawFlags & AnimationBlendMask;
            if (!IsSupportedDrawMode(Animation.Frames.front().DrawFlags))
            {
                return std::unexpected("Unsupported sprite blend for " + Object.ClassName + " in " + Path);
            }

            const int64_t GroundY = SpriteCoordinate(Object.Y);
            Result.Sprites.push_back({
                .SheetIndex = *SheetIndex,
                .ObjectIndex = ObjectIndex,
                .bShadow = bShadow,
                .Frame = Animation.Frames.front(),
                .X = float(SpriteCoordinate(Object.X)),
                .Y = float(GroundY) - (bShadow ? 0.f : Object.Altitude) - BodyLift(Object, bShadow),
                .Depth = SpriteDepth(GroundY, bShadow, Object.bInGround, Object.bZShadow),
                .Blend = DrawMode == AdditiveDrawMode ? ESpriteBlend::Additive : DrawMode == InverseSourceDrawMode ? ESpriteBlend::InverseSourceColor : ESpriteBlend::Opaque,
            });

            // A generator's Shadow-gaf also holds its light as animation 1, beside the shadow its Shadow-index names.
            if (bShadow && Object.SubType == GeneratorKind && !GafAnimations.front().Frames.empty())
            {
                FObjectSprite Light = Result.Sprites.back();
                Light.bShadow = false;
                Light.bGeneratorLight = true;
                Light.Frame = GafAnimations.front().Frames.front();
                Result.Sprites.push_back(Light);
            }

            const bool bDoor = Object.SubType == "lift" || Object.SubType == "gate";
            if (!bShadow && bDoor && ParseLevelFloat(Object.Properties.Find("Use-delta-packing")).value_or(0.f) != 0.f)
            {
                FObjectSprite Base = Result.Sprites.back();
                Base.bDeltaBase = true;
                Result.Sprites.insert(Result.Sprites.end() - 1, Base);
            }

            // The top shares the body's depth key and is drawn after it.
            const size_t TopIndex = size_t(Object.GafIndex - 1 + ObjectDirectionCount);
            if (!bShadow && Object.SubType == TankKind && TopIndex < GafAnimations.size() && GafAnimations[TopIndex].Frames.size() == ObjectDirectionCount)
            {
                FObjectSprite Top = Result.Sprites.back();
                Top.bTop = true;
                Top.Frame = GafAnimations[TopIndex].Frames[Index - size_t(Object.GafIndex - 1)];
                Result.Sprites.push_back(Top);
            }

            if (!bShadow && Object.SubType == TurretKind && TopIndex < GafAnimations.size() && !GafAnimations[TopIndex].Frames.empty())
            {
                FObjectSprite Base = Result.Sprites.back();
                Base.bTurretBase = true;
                Base.Frame = GafAnimations[TopIndex].Frames.front();
                Result.Sprites.insert(Result.Sprites.end() - 1, Base);
            }
        }
    }

    return {};
}

std::expected<FObjectSprites, std::string> CreateObjectSprites(FResourceArchive& Archive, FRenderer& Renderer, const FLevel& Level)
{
    // Collect unique object GAF paths, read their raw bytes sequentially, then decode and pack their sprite sheets in parallel across CPU cores.
    std::vector<std::string> UniquePaths;
    std::unordered_map<std::string, size_t> Seen;
    for (const FLevelObject& Object : Level.Objects)
    {
        for (const bool bShadow : { true, false })
        {
            const std::string& Path = bShadow ? Object.ShadowGafPath : Object.GafPath;
            const int BaseIndex = bShadow ? Object.ShadowIndex : Object.GafIndex;
            if (!Path.empty() && BaseIndex != 0 && Seen.try_emplace(Path, UniquePaths.size()).second)
            {
                UniquePaths.push_back(Path);
            }
        }
    }

    std::vector<std::optional<std::vector<uint8_t>>> RawFiles(UniquePaths.size());
    for (size_t Index = 0; Index < UniquePaths.size(); ++Index)
    {
        RawFiles[Index] = Archive.Read(UniquePaths[Index]);
    }

    struct FDecodedSheet
    {
        bool bOk = false;
        FPackedSheet Packed;
        std::vector<Gaf::FAnimation> Animations;
    };

    std::vector<FDecodedSheet> Decoded(UniquePaths.size());
    std::atomic<size_t> NextIndex{ 0 };
    const auto Worker = [&]
    {
        for (;;)
        {
            const size_t Index = NextIndex.fetch_add(1, std::memory_order_relaxed);
            if (Index >= UniquePaths.size())
            {
                break;
            }

            if (!RawFiles[Index])
            {
                continue;
            }

            if (std::optional<FObjectGaf> Gaf = DecodeObjectGaf(*RawFiles[Index]))
            {
                Decoded[Index].Packed = FRenderer::PackSpriteSheet(Gaf->Bitmaps);
                Decoded[Index].Animations = std::move(Gaf->Animations);
                Decoded[Index].bOk = true;
            }
        }
    };

    const size_t ThreadCount = std::min(UniquePaths.size(), std::max<size_t>(1, std::thread::hardware_concurrency()));
    if (ThreadCount > 1)
    {
        std::vector<std::jthread> Threads;
        Threads.reserve(ThreadCount - 1);
        for (size_t Index = 1; Index < ThreadCount; ++Index)
        {
            Threads.emplace_back(Worker);
        }

        Worker();
    }
    else
    {
        Worker();
    }

    FObjectSprites Result;
    Result.Sheets.reserve(UniquePaths.size());
    Result.Animations.reserve(UniquePaths.size());
    for (size_t Index = 0; Index < UniquePaths.size(); ++Index)
    {
        if (!Decoded[Index].bOk)
        {
            return std::unexpected("Cannot decode object GAF " + UniquePaths[Index]);
        }

        Result.SheetIndices.emplace(UniquePaths[Index], Result.Sheets.size());
        Result.Sheets.push_back(Renderer.UploadSpriteSheet(Decoded[Index].Packed));
        Result.Animations.push_back(std::move(Decoded[Index].Animations));
    }

    for (size_t ObjectIndex = 0; ObjectIndex < Level.Objects.size(); ++ObjectIndex)
    {
        if (std::expected<void, std::string> Added = AddObjectSprites(Result, Archive, Renderer, Level, ObjectIndex); !Added)
        {
            return std::unexpected(Added.error());
        }
    }

    std::stable_sort(Result.Sprites.begin(), Result.Sprites.end(), [](const FObjectSprite& A, const FObjectSprite& B) { return SpriteDrawsBefore(A.Depth, B.Depth); });
    return Result;
}

void UpdateObjectSprites(FObjectSprites& Sprites, const FLevel& Level, const std::vector<std::optional<FActorAnimation>>& Actors, const std::span<const FDoor> Doors,
    const std::span<const FPlacedAnimation> PlacedAnimations)
{
    std::vector<const FDoor*> DoorOf(Level.Objects.size(), nullptr);
    for (const FDoor& Door : Doors)
    {
        DoorOf[Door.ObjectIndex] = &Door;
    }

    std::vector<const FPlacedAnimation*> PlacedOf(Level.Objects.size(), nullptr);
    for (const FPlacedAnimation& Placed : PlacedAnimations)
    {
        PlacedOf[Placed.ObjectIndex] = &Placed;
    }

    for (FObjectSprite& Sprite : Sprites.Sprites)
    {
        // The light stands where the body does, 90 rows deeper (depth + 0x168), and shows only while its generator is closed.
        if (Sprite.bGeneratorLight)
        {
            const FLevelObject& Object = Level.Objects[Sprite.ObjectIndex];
            const FPlacedAnimation* const Light = PlacedOf[Sprite.ObjectIndex];
            const std::vector<Gaf::FAnimationFrame>& Frames = Sprites.Animations[Sprite.SheetIndex].front().Frames;
            const uint32_t Frame = !Light || Light->bHidden || Light->Playback.bEnded ? 0 : Light->Playback.Frame;
            Sprite.Frame = Frame >= 1 && Frame <= Frames.size() ? Frames[Frame - 1] : Gaf::FAnimationFrame{};
            Sprite.Blend = FrameBlend(Sprite.Frame);
            constexpr int64_t LightDepthBias = 0x168;
            const int64_t GroundY = SpriteCoordinate(Object.Y);
            Sprite.X = float(SpriteCoordinate(Object.X));
            Sprite.Y = float(GroundY) - Object.Altitude - BodyLift(Object, false);
            Sprite.Depth = SpriteDepth(GroundY, false, Object.bInGround, Object.bZShadow) + LightDepthBias;
            continue;
        }

        const FLevelObject& Object = Level.Objects[Sprite.ObjectIndex];
        const std::vector<Gaf::FAnimation>& Animations = Sprites.Animations[Sprite.SheetIndex];
        const Gaf::FAnimation& Animation = Animations[ObjectAnimationIndex(Object, Sprite.bShadow)];
        Sprite.Frame = Animation.Frames.empty() ? Gaf::FAnimationFrame{} : Animation.Frames.front();
        // An actor is drawn only from the view's cells, with the frames its last object pass chose.
        if (const std::optional<FActorAnimation>& Actor = Actors[Sprite.ObjectIndex]; Actor && !Sprite.bTop)
        {
            const size_t Index = Sprite.bShadow ? Actor->ShadowAnimation : Actor->BodyAnimation;
            const uint32_t Frame = Sprite.bShadow ? Actor->ShadowFrame : Actor->BodyFrame;
            const bool bShown = Actor->bInView && Index < Animations.size() && Frame >= 1 && Frame <= Animations[Index].Frames.size();
            Sprite.Frame = bShown ? Animations[Index].Frames[Frame - 1] : Gaf::FAnimationFrame{};
        }

        if (const FPlacedAnimation* const Placed = PlacedOf[Sprite.ObjectIndex]; Placed && !Sprite.bShadow)
        {
            const std::vector<Gaf::FAnimationFrame>& Frames = Animations[Placed->Animation].Frames;
            const uint32_t Frame = Placed->Playback.bEnded ? 0 : Placed->Playback.Frame;
            Sprite.Frame = Frame >= 1 && Frame <= Frames.size() ? Frames[Frame - 1] : Gaf::FAnimationFrame{};
        }

        // A gate or lift shows the animation its state machine plays.
        if (const FDoor* const Door = DoorOf[Sprite.ObjectIndex]; Door && !Sprite.bShadow)
        {
            const size_t Index = size_t(Object.GafIndex - 1) + Door->Animation;
            const uint32_t Frame = Sprite.bDeltaBase ? 1 : Door->Playback.bEnded ? 0 : Door->Playback.Frame;
            const bool bShown = Index < Animations.size() && Frame >= 1 && Frame <= Animations[Index].Frames.size();
            Sprite.Frame = bShown ? Animations[Index].Frames[Frame - 1] : Gaf::FAnimationFrame{};
        }

        if (Sprite.bTop)
        {
            const int Direction = Object.Direction < ObjectDirectionCount ? Object.Direction : 0;
            const size_t Frame = Object.TopPose > 0 ? size_t(Object.TopPose - 1) : size_t(Direction);
            Sprite.Frame = Sprites.Animations[Sprite.SheetIndex][size_t(Object.GafIndex - 1 + ObjectDirectionCount)].Frames[Frame];
        }

        if (Sprite.bTurretBase)
        {
            Sprite.Frame = Sprites.Animations[Sprite.SheetIndex][size_t(Object.GafIndex - 1 + ObjectDirectionCount)].Frames.front();
        }

        // A wreck has lost its upper half: a tank's top or a turret's gun.
        else if (Object.bWrecked && !Sprite.bShadow && (Sprite.bTop || Object.SubType == TurretKind))
        {
            Sprite.Frame = {};
        }

        const uint32_t DrawMode = Sprite.Frame.DrawFlags & AnimationBlendMask;
        Sprite.Blend = DrawMode == AdditiveDrawMode ? ESpriteBlend::Additive : DrawMode == InverseSourceDrawMode ? ESpriteBlend::InverseSourceColor : ESpriteBlend::Opaque;
        const int64_t GroundY = SpriteCoordinate(Object.Y);
        Sprite.X = float(SpriteCoordinate(Object.X));
        Sprite.Y = float(GroundY) - (Sprite.bShadow ? 0.f : Object.Altitude) - BodyLift(Object, Sprite.bShadow);
        Sprite.Depth = SpriteDepth(GroundY, Sprite.bShadow, Object.bInGround, Object.bZShadow);
    }

    std::stable_sort(Sprites.Sprites.begin(), Sprites.Sprites.end(), [](const FObjectSprite& A, const FObjectSprite& B) { return SpriteDrawsBefore(A.Depth, B.Depth); });
}

