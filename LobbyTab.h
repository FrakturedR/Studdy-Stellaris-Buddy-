#pragma once
#include <windows.h>
#include <gdiplus.h>

void LobbyTab_HandleChar(WPARAM wParam);
void LobbyTab_HandleKeyDown(WPARAM wParam);
void LobbyTab_HandleMouse(UINT msg, WPARAM wParam, LPARAM lParam);
void LobbyTab_HandleFocus(UINT msg, WPARAM wParam, LPARAM lParam);

void CreateLobbyTabEditBox(HWND parent);
void CreateLobbyTabEditOverlay(HWND parent);
void SetLobbyTextboxOverlayVisible(bool visible);
void SetLobbyTextboxOverlayHotkeyVisible(bool visible);
void BringLobbyOverlayTextboxToFront();
void UpdateLobbyTextboxOverlayPosition(HWND parent);

// Drawing entry
void DrawLobbyTab(Gdiplus::Graphics& g);

// INI load/save for Lobby section
void Lobby_LoadSettings();
void Lobby_SaveSettings();

// Query editing state for global input routing
bool Lobby_IsEditing();
