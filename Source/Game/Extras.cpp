#include "Game/Extras.h"

#include "Game/Input.h"
#include "Game/Language.h"
#include "Game/Loop.h"
#include "Game/Verify.h"
#include "Pg/Avi.h"
#include "Pg/Indeo5.h"
#include "Pg/Sound.h"
#include "Pg/Tga.h"
#include "Platform/Window.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>

namespace
{
// The mouse wheel's turns since the slide show last looked, which GLFW reports only through a callback.
double SlideScroll = 0.;

// The intro's file and its container, whose frames point into the file.
struct FIntro
{
    std::vector<uint8_t> File;
    Avi::FMovie Movie;
};

std::unique_ptr<FIntro> LoadIntro(const std::filesystem::path& DataFolder)
{
    const std::optional<std::filesystem::path> Path = FindIntro(DataFolder);
    std::ifstream Stream = Path ? std::ifstream(*Path, std::ios::binary) : std::ifstream();
    if (!Stream)
    {
        return nullptr;
    }

    auto Intro = std::make_unique<FIntro>();
    Intro->File.assign(std::istreambuf_iterator<char>(Stream), {});
    std::optional<Avi::FMovie> Movie = Avi::Read(Intro->File);
    if (!Movie || Movie->VideoCompression != Avi::FourCc("IV50") || Movie->Frames.empty() || Movie->Width == 0 || Movie->Height == 0)
    {
        return nullptr;
    }

    Intro->Movie = std::move(*Movie);
    return Intro;
}

// WAVE_FORMAT_MPEGLAYER3, the intro's sound.
constexpr uint16_t Mp3Format = 0x55;

}

// ShowImageWait at 00404950: an image centred on the screen for up to 5 seconds; WaitForInput (00404910) ends the wait early on a key or a mouse button.
void ShowImage(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const std::string_view Path)
{
    constexpr uint32_t WaitMilliseconds = 5000;
    const std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, Path);
    if (!Gaf || Gaf->Animations.empty() || Gaf->Animations.front().Frames.empty() || Gaf->Animations.front().Frames.front().BitmapIndex == 0)
    {
        return;
    }

    const Gaf::FAnimationFrame& Frame = Gaf->Animations.front().Frames.front();
    const Gaf::FFrame& Bitmap = Gaf->Bitmaps[Frame.BitmapIndex - 1];
    const FSpriteSheet Sheet = Renderer.CreateSpriteSheet(Gaf->Bitmaps);
    const float X = float((int(ScreenWidth) - int(Bitmap.Width)) / 2 - Bitmap.TrimX);
    const float Y = float((int(ScreenHeight) - int(Bitmap.Height)) / 2 - Bitmap.TrimY);
    // A fresh press, so the fire held as the player died does not skip it.
    FInputPress AnyInput(Window);
    const uint32_t Start = ClockMilliseconds();
    while (!glfwWindowShouldClose(Window) && ClockMilliseconds() - Start < WaitMilliseconds)
    {
        PollEvents(Window);
        if (AnyInput.Poll())
        {
            break;
        }

        if (Renderer.BeginFrame())
        {
            Renderer.DrawSprite(Sheet, Frame.BitmapIndex - 1, X, Y);
            Renderer.EndFrame();
        }
    }
}

// The story and ending screens' text page (ShowTextPage at 004027f0 with the callback at 00402640): a full-screen Targa image and a text in v-bonus.gaf font 4 with word wrap from Left, 100 to the screen's right edge, until a key or mouse button goes down (FUN_00401880).
// A non-zero timeout also closes it, counted in display frames by FUN_00450d50.
void ShowTextPage(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const FPanel& Panel, const std::string_view ImagePath,
    const std::string_view TextPath, const int32_t Left, const uint32_t TimeoutMilliseconds)
{
    constexpr size_t PageFont = 4;
    constexpr int32_t PageTop = 100;
    const std::optional<std::vector<uint8_t>> ImageFile = Archive.Read(ImagePath);
    const std::optional<std::vector<uint8_t>> TextFile = Archive.Read(TextPath);
    const std::optional<Gaf::FFrame> Image = ImageFile ? LoadTga(*ImageFile) : std::nullopt;
    if (!Image || !TextFile)
    {
        return;
    }

    const FSpriteSheet ImageSheet = Renderer.CreateSpriteSheet({ *Image });
    const FSpriteSheet FontSheet = Renderer.CreateSpriteSheet(Panel.GetBitmaps(EHudSheet::Bonus));
    const std::string Text(TextFile->begin(), TextFile->end());
    const std::vector<FHudSprite> Glyphs = Panel.DrawPage(PageFont, Text, Left, PageTop, int32_t(ScreenWidth));
    const auto Inputs = [Window]
    {
        std::vector<bool> Down;
        for (int Key = GLFW_KEY_SPACE; Key <= GLFW_KEY_LAST; ++Key)
        {
            Down.push_back(glfwGetKey(Window, Key) == GLFW_PRESS);
        }

        Down.push_back(glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS);
        Down.push_back(glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS);
        Down.push_back(IsGamepadConfirmDown());
        return Down;
    };

    std::vector<bool> Previous = Inputs();
    const uint32_t Start = ClockMilliseconds();
    while (!glfwWindowShouldClose(Window) && (TimeoutMilliseconds == 0 || ClockMilliseconds() - Start < TimeoutMilliseconds))
    {
        PollEvents(Window);
        const std::vector<bool> Now = Inputs();
        bool bPressed = false;
        for (size_t Index = 0; Index < Now.size(); ++Index)
        {
            bPressed = bPressed || (Now[Index] && !Previous[Index]);
        }

        if (bPressed)
        {
            break;
        }

        Previous = Now;
        if (Renderer.BeginFrame())
        {
            Renderer.DrawSprite(ImageSheet, 0, 0.f, 0.f);
            for (const FHudSprite& Glyph : Glyphs)
            {
                const Gaf::FAnimationFrame& Frame = Glyph.Frame;
                Renderer.DrawSprite(FontSheet, Frame.BitmapIndex - 1, Glyph.X + float(Frame.OffsetX), Glyph.Y + float(Frame.OffsetY), false, false, FrameBlend(Frame),
                    1.f, 1.f, UINT32_MAX, Glyph.Diffuse, Glyph.Specular);
            }

            Renderer.EndFrame();
        }
    }
}

// ShowNetworkFailure (00446120) when the finale ends: over a black screen the lines of PTR_s_____GENERAL_NETWORK_FAILURE_____0050d740 type out at 100, from 100 and 20 apart, one a second, until 10 seconds pass or a key or button goes down.
void ShowNetworkFailure(GLFWwindow* const Window, FRenderer& Renderer, const FPanel& Panel)
{
    constexpr std::array<std::string_view, 5> Lines = { "... GENERAL NETWORK FAILURE ...", "", "... DISCONNECTED ...", "", "... SYSTEM HALTED ..." };
    constexpr int32_t LineX = 100;
    constexpr int32_t FirstLineY = 100;
    constexpr int32_t LineStep = 0x14;
    constexpr int32_t LinePeriodMilliseconds = 1000;
    constexpr int32_t ScreenMilliseconds = 10000;
    constexpr uint32_t LineLifeMilliseconds = 360000;
    // MessageAddText gets the panel's font (session +0x20a8), the port's panel font 3.
    constexpr uint32_t LineFont = 3;
    // FUN_004315b0 colours each line green.
    constexpr uint32_t LineColor = 0xff00;
    const FSpriteSheet Sheet = Renderer.CreateSpriteSheet(Panel.GetBitmaps(EHudSheet::Panel));
    FMessages Messages;
    FInputPress Input(Window);
    uint32_t Last = ClockMilliseconds();
    int32_t Elapsed = 0;
    int32_t LineTimer = 0;
    size_t Line = 0;
    while (!glfwWindowShouldClose(Window) && Elapsed < ScreenMilliseconds)
    {
        PollEvents(Window);
        if (Input.Poll())
        {
            break;
        }

        const uint32_t Now = ClockMilliseconds();
        const int32_t Step = int32_t(Now - Last);
        Last = Now;
        Elapsed += Step;
        LineTimer -= Step;
        if (LineTimer < 1 && Line < Lines.size())
        {
            LineTimer = LinePeriodMilliseconds;
            Messages.Add({
                .Text = std::string(Localize(Lines[Line])),
                .X = float(LineX),
                .Y = float(FirstLineY + LineStep * int32_t(Line)),
                .LifeMilliseconds = LineLifeMilliseconds,
                .bTypewriter = true,
                .Gaf = EMessageGaf::Panel,
                .Font = LineFont,
                .Color = { .Diffuse = LineColor },
            }, EMessagePlacement::Always);
            ++Line;
        }

        if (Renderer.BeginFrame())
        {
            std::vector<FHudSprite> Sprites;
            const FMessages::FDraw Draw = [&](const FMessage& Message, const int32_t X, const int32_t Y, const std::string_view Text)
            {
                Panel.DrawMessage(Sprites, Message, X, Y, Text);
            };

            Messages.Update(Step, 0, 0, &Draw);
            for (const FHudSprite& Hud : Sprites)
            {
                DrawHudSprite(Renderer, Sheet, Hud);
            }

            Renderer.EndFrame();
        }
    }
}

// The credits (ShowCredits at 00402990 with the scroller at 00402400): credits.gaf, and credits-en.txt (credits-fr.txt in Russian) in v-menu.gaf font 4 rising from the bottom of the clip 380, 0 to 639, 479 by half a pixel per step, until it has passed the top or a key or mouse button goes down.
void ShowCredits(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art)
{
    constexpr int32_t ClipLeft = 380;
    constexpr int32_t ClipRight = 639;
    constexpr int32_t ClipBottom = 479;
    constexpr size_t CreditsFont = 4;
    // The scroller's speed argument, 500, times 0.001.
    constexpr float RisePerStep = 0.5f;
    const std::optional<FObjectGaf> Picture = LoadObjectGaf(Archive, "common\\data\\extra\\credits.gaf");
    const std::optional<std::vector<uint8_t>> TextFile = Archive.Read(std::format("common\\data\\extra\\credits-{}.txt", TextSuffix()));
    if (!Picture || Picture->Animations.empty() || Picture->Animations.front().Frames.empty() || !TextFile)
    {
        return;
    }

    const std::string Text(TextFile->begin(), TextFile->end());
    const FSpriteSheet PictureSheet = Renderer.CreateSpriteSheet(Picture->Bitmaps);
    const FSpriteSheet FontSheet = Renderer.CreateSpriteSheet(Art.GetBitmaps(EHudSheet::VMenu));
    const Gaf::FAnimationFrame& Frame = Picture->Animations.front().Frames.front();
    const std::vector<FHudSprite> Lines = Art.DrawPage(CreditsFont, Text, ClipLeft, 0, ClipRight);
    float TextHeight = 0.f;
    for (const FHudSprite& Glyph : Lines)
    {
        const std::vector<Gaf::FFrame>& Bitmaps = Art.GetBitmaps(EHudSheet::VMenu);
        if (Glyph.Frame.BitmapIndex >= 1 && Glyph.Frame.BitmapIndex <= Bitmaps.size())
        {
            TextHeight = std::max(TextHeight, Glyph.Y + float(Bitmaps[Glyph.Frame.BitmapIndex - 1].Height));
        }
    }

    const uint32_t FramePeriod = DisplayFramePeriod();
    FFrameClock Clock(FramePeriod);
    FInputPress Input(Window);
    float Top = float(ClipBottom);
    while (!glfwWindowShouldClose(Window) && Top + TextHeight >= 0.f)
    {
        PollEvents(Window);
        if (Input.Poll())
        {
            break;
        }

        for (uint32_t Remaining = Clock.Poll(ClockMilliseconds()); Remaining != 0;)
        {
            NextGameStep(Remaining, FramePeriod, false);
            Top -= RisePerStep;
        }

        if (Renderer.BeginFrame())
        {
            if (Frame.BitmapIndex != 0)
            {
                Renderer.DrawSprite(PictureSheet, Frame.BitmapIndex - 1, float(int32_t(ScreenWidth) / 2 + Frame.OffsetX), float(int32_t(ScreenHeight) / 2 + Frame.OffsetY));
            }

            for (FHudSprite Glyph : Lines)
            {
                Glyph.Y += float(TruncateLow(Top));
                DrawHudSprite(Renderer, FontSheet, Glyph);
            }

            Renderer.EndFrame();
        }
    }
}

// vz-slide.rsc's slides (slides\slide-001.tga to slide-031.tga) that decode, in order; none without the archive beside vz-data.rsc.
// Failed, when given, counts the slides present that do not decode.
std::vector<Gaf::FFrame> LoadSlides(const std::filesystem::path& DataFolder, size_t* const Failed)
{
    constexpr int LastSlide = 0x1f;
    std::optional<std::filesystem::path> SlidePath;
    std::error_code Error;
    for (const std::filesystem::directory_entry& Entry : std::filesystem::directory_iterator(DataFolder, Error))
    {
        std::string Name = Entry.path().filename().string();
        std::ranges::transform(Name, Name.begin(), [](const unsigned char Character) { return char(std::tolower(Character)); });
        if (Name == "vz-slide.rsc")
        {
            SlidePath = Entry.path();
        }
    }

    std::vector<Gaf::FFrame> Slides;
    FResourceArchive Archive;
    if (!SlidePath || !Archive.Open(*SlidePath))
    {
        return Slides;
    }

    for (int Slide = 1; Slide <= LastSlide; ++Slide)
    {
        const std::optional<std::vector<uint8_t>> File = Archive.Read(std::format("slides\\slide-{:03}.tga", Slide));
        if (std::optional<Gaf::FFrame> Image = File ? LoadTga(*File) : std::nullopt)
        {
            Slides.push_back(std::move(*Image));
        }
        else if (File && Failed)
        {
            ++*Failed;
        }
    }

    return Slides;
}

// The slide show (ShowSlides at 00404aa0): the slides, each centred for 4 seconds, round again; in the original any key or mouse button ends it.
// The port lets the player step through them: the left button, Right or the wheel turned down go to the next slide, the right button, Left or the wheel turned up back to the one before, and Escape ends it.
// A slide left alone still moves on after 4 seconds.
void ShowSlides(GLFWwindow* const Window, FRenderer& Renderer, const std::vector<Gaf::FFrame>& Slides)
{
    constexpr uint32_t SlideMilliseconds = 4000;
    if (Slides.empty())
    {
        return;
    }

    enum class EStep : uint8_t
    {
        Stay,
        Next,
        Back,
        Exit,
    };

    enum EControl : size_t
    {
        LeftButton,
        RightKey,
        RightButton,
        LeftKey,
        EscapeKey,
        ControlCount,
    };

    std::array<bool, ControlCount> WasDown{};
    const auto ReadStep = [&]
    {
        const std::array<bool, ControlCount> Down = {
            glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS,
            glfwGetKey(Window, GLFW_KEY_RIGHT) == GLFW_PRESS,
            glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS,
            glfwGetKey(Window, GLFW_KEY_LEFT) == GLFW_PRESS,
            glfwGetKey(Window, GLFW_KEY_ESCAPE) == GLFW_PRESS,
        };

        const auto Pressed = [&](const EControl Control) { return Down[Control] && !WasDown[Control]; };
        const double Scroll = std::exchange(SlideScroll, 0.);
        EStep Step = EStep::Stay;
        if (Pressed(EscapeKey))
        {
            Step = EStep::Exit;
        }
        else if (Pressed(LeftButton) || Pressed(RightKey) || Scroll < 0.)
        {
            Step = EStep::Next;
        }
        else if (Pressed(RightButton) || Pressed(LeftKey) || Scroll > 0.)
        {
            Step = EStep::Back;
        }

        WasDown = Down;
        return Step;
    };

    const GLFWscrollfun PreviousScroll = glfwSetScrollCallback(Window, [](GLFWwindow*, double, const double Turn) { SlideScroll += Turn; });
    SlideScroll = 0.;
    ReadStep();
    for (size_t Index = 0; !glfwWindowShouldClose(Window);)
    {
        const Gaf::FFrame& Image = Slides[Index];
        Renderer.ReleaseSpriteSheets();
        const FSpriteSheet Sheet = Renderer.CreateSpriteSheet({ Image });
        const float X = float((int32_t(ScreenWidth) - int32_t(Image.Width)) / 2);
        const float Y = float((int32_t(ScreenHeight) - int32_t(Image.Height)) / 2);
        const uint32_t Start = ClockMilliseconds();
        EStep Step = EStep::Stay;
        while (Step == EStep::Stay && !glfwWindowShouldClose(Window))
        {
            PollEvents(Window);
            Step = ReadStep();
            if (Step == EStep::Stay && ClockMilliseconds() - Start >= SlideMilliseconds)
            {
                Step = EStep::Next;
            }

            if (Renderer.BeginFrame())
            {
                Renderer.DrawSprite(Sheet, 0, X, Y);
                Renderer.EndFrame();
            }
        }

        if (Step == EStep::Exit)
        {
            break;
        }

        Index = Step == EStep::Back ? (Index + Slides.size() - 1) % Slides.size() : (Index + 1) % Slides.size();
    }

    glfwSetScrollCallback(Window, PreviousScroll);
    Renderer.ReleaseSpriteSheets();
}

// Intro.avi beside the archive, whatever its case (IntroPresent at 00403370).
std::optional<std::filesystem::path> FindIntro(const std::filesystem::path& DataFolder)
{
    std::error_code Error;
    for (const std::filesystem::directory_entry& Entry : std::filesystem::directory_iterator(DataFolder, Error))
    {
        std::string Name = Entry.path().filename().string();
        std::ranges::transform(Name, Name.begin(), [](const unsigned char Character) { return char(std::tolower(Character)); });
        if (Name == "intro.avi")
        {
            return Entry.path();
        }
    }

    return std::nullopt;
}

// PlayIntro at 004033b0: Intro.avi through MCI's avivideo device (AviOpen at 0047c6f0) with the music stopped, until it ends or a key goes down.
// AviOpen fits the video to the screen with its aspect kept and centres it, but puts the right edge at left + width - 5, so it shows 4 pixels narrower: 636x360 at (0, 60).
void PlayIntro(GLFWwindow* const Window, FRenderer& Renderer, const std::filesystem::path& DataFolder)
{
    const std::unique_ptr<FIntro> Intro = LoadIntro(DataFolder);
    if (!Intro)
    {
        std::fprintf(stderr, "Cannot play the intro.\n");
        return;
    }

    const Avi::FMovie& Movie = Intro->Movie;
    const bool bMusic = GameAudio && GameAudio->GetMusicTrack() != 0;
    if (GameAudio)
    {
        GameAudio->RestoreMusic();
        if (std::optional<Sound::FSample> Sound = Movie.SoundFormat == Mp3Format ? Sound::DecodeMp3(Movie.Sound) : std::nullopt)
        {
            GameAudio->PlayMovieSound(std::make_shared<const Sound::FSample>(std::move(*Sound)));
        }
    }

    constexpr int32_t RightEdgeShortfall = 4;
    const bool bFitHeight = ScreenHeight / float(Movie.Height) < ScreenWidth / float(Movie.Width);
    const int32_t FitWidth = bFitHeight ? int32_t(ScreenHeight * float(Movie.Width) / float(Movie.Height)) : int32_t(ScreenWidth);
    const int32_t FitHeight = bFitHeight ? int32_t(ScreenHeight) : int32_t(ScreenWidth * float(Movie.Height) / float(Movie.Width));
    const float Left = float((int32_t(ScreenWidth) - FitWidth) / 2);
    const float Top = float((int32_t(ScreenHeight) - FitHeight) / 2);
    const float ScaleX = float(FitWidth - RightEdgeShortfall) / float(Movie.Width);
    const float ScaleY = float(FitHeight) / float(Movie.Height);

    constexpr uint64_t MicrosecondsPerMillisecond = 1000;
    Indeo5::FDecoder Decoder;
    const FSpriteSheet Sheet = Renderer.CreateVideoSheet(Movie.Width, Movie.Height);
    std::vector<uint32_t> Pixels(size_t{ Movie.Width } * Movie.Height);
    FInputPress Input(Window);
    const uint32_t Start = ClockMilliseconds();
    size_t Decoded = 0;
    while (!glfwWindowShouldClose(Window))
    {
        PollEvents(Window);
        if (Input.Poll())
        {
            break;
        }

        // MCI keeps the picture on time with the sound, dropping frames behind it.
        const size_t Due = size_t(uint64_t(ClockMilliseconds() - Start) * MicrosecondsPerMillisecond / Movie.FrameMicroseconds) + 1;
        if (Due > Movie.Frames.size())
        {
            break;
        }

        bool bNewPicture = false;
        std::expected<void, std::string> Result;
        for (; Decoded < Due && Result; ++Decoded)
        {
            Result = Decoder.Decode(Movie.Frames[Decoded]);
            bNewPicture = bNewPicture || !Movie.Frames[Decoded].empty();
        }

        if (!Result)
        {
            std::fprintf(stderr, "Intro frame %zu: %s\n", Decoded - 1, Result.error().c_str());
            break;
        }

        if (bNewPicture && Decoder.GetWidth() == Movie.Width && Decoder.GetHeight() == Movie.Height)
        {
            Decoder.ConvertToRgba(Pixels);
            Renderer.UpdateVideoSheet(Sheet, Pixels);
        }

        if (Renderer.BeginFrame())
        {
            Renderer.DrawSprite(Sheet, 0, Left, Top, false, false, ESpriteBlend::Opaque, ScaleX, ScaleY);
            Renderer.EndFrame();
        }
    }

    if (GameAudio)
    {
        GameAudio->StopMovieSound();
        if (bMusic)
        {
            GameAudio->StartMusic();
        }
    }

    Renderer.ReleaseSpriteSheets();
}

// Decodes every frame of Intro.avi, checking each band against its checksum, and its sound.
int VerifyIntro(const std::filesystem::path& DataFolder)
{
    const std::unique_ptr<FIntro> Intro = LoadIntro(DataFolder);
    if (!Intro)
    {
        std::printf("Intro: cannot read Intro.avi\n");
        return 1;
    }

    Indeo5::FDecoder Decoder;
    size_t Pictures = 0;
    for (size_t Index = 0; Index < Intro->Movie.Frames.size(); ++Index)
    {
        if (const std::expected<void, std::string> Result = Decoder.Decode(Intro->Movie.Frames[Index]); !Result)
        {
            std::printf("Intro: frame %zu: %s\n", Index, Result.error().c_str());
            return 1;
        }

        Pictures += !Intro->Movie.Frames[Index].empty();
    }

    const std::optional<Sound::FSample> Sound = Intro->Movie.SoundFormat == Mp3Format ? Sound::DecodeMp3(Intro->Movie.Sound) : std::nullopt;
    if (!Sound || Sound->Rate == 0)
    {
        std::printf("Intro: cannot decode the sound\n");
        return 1;
    }

    constexpr double MicrosecondsPerSecond = 1e6;
    std::printf("Intro: %zu frames, %zu pictures, %ux%u, %.1f s of picture and %.1f s of sound\n", Intro->Movie.Frames.size(), Pictures, Decoder.GetWidth(),
        Decoder.GetHeight(), double(Intro->Movie.Frames.size()) * Intro->Movie.FrameMicroseconds / MicrosecondsPerSecond, double(Sound->FrameCount()) / Sound->Rate);
    return 0;
}

// The score table (ScoreShowTable at 00401c40 with ScoreDrawLoop at 00401670): score.gaf, then the table, until a key or mouse button goes down.
// Record, when given, joins vz.sco first (SaveScores at 0043e470 with its second argument set), and its row is brightened.
void ShowScores(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art, const std::optional<FScoreRecord>& Record)
{
    const std::filesystem::path Path = GameFolder / "vz.sco";
    FScoreTable Table = ReadScores(Path);
    const size_t Rank = Record ? InsertScore(Table, *Record) : 0;
    if (Rank != 0 && !WriteScores(Path, Table))
    {
        std::fprintf(stderr, "Cannot write %s\n", Path.string().c_str());
    }

    const std::optional<FObjectGaf> Picture = LoadObjectGaf(Archive, "common\\data\\extra\\score.gaf");
    const FSpriteSheet PictureSheet = Picture ? Renderer.CreateSpriteSheet(Picture->Bitmaps) : FSpriteSheet{};
    const FSpriteSheet FontSheet = Renderer.CreateSpriteSheet(Art.GetBitmaps(EHudSheet::VMenu));
    const std::vector<FHudSprite> Sprites = DrawScores(Art, Table, Rank);
    const std::optional<FScoreStrip> Strip = ScoreHighlightStrip(Art, Rank);
    FInputPress Input(Window);
    while (!glfwWindowShouldClose(Window) && !Input.Poll())
    {
        PollEvents(Window);
        if (Renderer.BeginFrame())
        {
            if (Picture && !Picture->Animations.empty() && !Picture->Animations.front().Frames.empty() && Picture->Animations.front().Frames.front().BitmapIndex != 0)
            {
                const Gaf::FAnimationFrame& Frame = Picture->Animations.front().Frames.front();
                Renderer.DrawSprite(PictureSheet, Frame.BitmapIndex - 1, float(int32_t(ScreenWidth) / 2 + Frame.OffsetX), float(int32_t(ScreenHeight) / 2 + Frame.OffsetY));
            }

            for (const FHudSprite& Sprite : Sprites)
            {
                DrawHudSprite(Renderer, FontSheet, Sprite);
            }

            if (Strip)
            {
                Renderer.DoubleRect(float(Strip->Left), float(Strip->Top), float(Strip->Right - Strip->Left), float(Strip->Bottom - Strip->Top));
            }

            Renderer.EndFrame();
        }
    }
}

