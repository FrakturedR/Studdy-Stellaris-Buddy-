// Copyright (c) 2025
//
// Definitions for the Format tab.  The functions declared here
// provide all of the drawing and event handling required to
// implement a multi‑canvas text editor with save/load support.
//
// The Format tab manages four independent text canvases.  The user
// can switch between canvases using the vertical buttons, edit text
// directly by typing, and persist or restore their work via the
// Save and Load buttons.  All file operations store data in a
// directory named "Format" relative to the executable.

#pragma once

#include <windows.h>
#include <gdiplus.h>

// Draw the Format tab using GDI+.  This should be called from the
// paint handler whenever the current tab is the Format tab.  It
// draws the left and right panels, the editing surface, the canvas
// selector buttons, the save/load controls and a bottom bar.
void DrawFormatTab(Gdiplus::Graphics& g);

// Handle a mouse click on the Format tab.  The caller should
// translate the click point into client coordinates before calling
// this function.  Any click inside one of the interactive
// rectangles will update the internal state and may trigger a file
// operation.
void FormatTab_HandleClick(POINT pt);

// Handle a character input when the Format tab is active.  The
// supplied character is appended to the currently active canvas.
// Special handling exists for newlines (carriage returns are
// normalised) and other printable characters.  Use
// FormatTab_HandleKeyDown to handle backspace.
void FormatTab_HandleChar(WPARAM wParam);

// Handle key down events for the Format tab.  Currently this only
// recognises backspace (VK_BACK) to remove the last character from
// the active canvas.  Other keys are ignored.
void FormatTab_HandleKeyDown(WPARAM wParam);
void FormatTab_HandleClick(int x, int y);
void FormatTab_HandleMouse(UINT uMsg, WPARAM wParam, LPARAM lParam);
void FormatTab_HandleFocus(UINT uMsg, WPARAM wParam, LPARAM lParam);
void CreateFormatTabEditBox(HWND parent);
void CreateFormatTabEditOverlay(HWND parent);
void BringOverlayTextboxToFront();
void SetTextboxOverlayVisible(bool visible);
void UpdateTextboxOverlayPosition(HWND parent);
void SetTextboxOverlayHotkeyVisible(bool visible);
bool FormatTab_IsActiveTextBox();