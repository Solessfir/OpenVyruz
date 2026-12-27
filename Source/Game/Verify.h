#pragma once

#include "Game/Input.h"
#include "Game/Level.h"
#include "Pg/Gaf.h"
#include "Pg/ResourceArchive.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

inline constexpr uint32_t AnimationBlendMask = 0xFE;
inline constexpr uint32_t AdditiveDrawMode = 6;
inline constexpr uint32_t InverseSourceDrawMode = 8;
inline constexpr int FourWayDirectionCount = 4;

struct FObjectGaf
{
    std::vector<Gaf::FFrame> Bitmaps;
    std::vector<Gaf::FAnimation> Animations;
};

int ObjectPoseCount(const FLevelObject& Object, bool bShadow);
size_t ObjectAnimationIndex(const FLevelObject& Object, bool bShadow);
bool IsSupportedDrawMode(uint32_t Flags);

std::optional<FObjectGaf> DecodeObjectGaf(std::span<const uint8_t> File);
std::optional<FObjectGaf> LoadObjectGaf(FResourceArchive& Archive, std::string_view Path);

int VerifyGafs(FResourceArchive& Archive);
int VerifyLevels(FResourceArchive& Archive);

std::string NameBoundKeys(std::string Page, const FKeyBindings& Bindings);
std::expected<std::string, std::string> VerifyInfoScreens(FResourceArchive& Archive);
bool VerifyBoundKeys();
