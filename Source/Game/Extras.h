#pragma once

#include "Game/Menu.h"
#include "Game/Panel.h"
#include "Game/Score.h"
#include "Pg/Gaf.h"
#include "Pg/ResourceArchive.h"
#include "Render/Renderer.h"

#include <GLFW/glfw3.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

void ShowImage(GLFWwindow* Window, FRenderer& Renderer, FResourceArchive& Archive, std::string_view Path);
void ShowTextPage(GLFWwindow* Window, FRenderer& Renderer, FResourceArchive& Archive, const FPanel& Panel, std::string_view ImagePath,
    std::string_view TextPath, int32_t Left, uint32_t TimeoutMilliseconds = 0);
void ShowNetworkFailure(GLFWwindow* Window, FRenderer& Renderer, const FPanel& Panel);
void ShowCredits(GLFWwindow* Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art);

std::vector<Gaf::FFrame> LoadSlides(const std::filesystem::path& DataFolder, size_t* Failed = nullptr);
void ShowSlides(GLFWwindow* Window, FRenderer& Renderer, const std::vector<Gaf::FFrame>& Slides);

std::optional<std::filesystem::path> FindIntro(const std::filesystem::path& DataFolder);
void PlayIntro(GLFWwindow* Window, FRenderer& Renderer, const std::filesystem::path& DataFolder);
int VerifyIntro(const std::filesystem::path& DataFolder);

void ShowScores(GLFWwindow* Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art, const std::optional<FScoreRecord>& Record);
