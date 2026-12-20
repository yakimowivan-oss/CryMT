#pragma once
#include <string>

// Installs or removes the CryMT shader paks (Game\zzCryMT.pak and CryMT\paks\*).
// Returns an empty string on success or a localized error message on failure.
std::wstring CryMTInstallGiShaders(const std::wstring& dir, const std::wstring& game, bool russian);
void CryMTRemoveGiShaders(const std::wstring& dir, const std::wstring& game, bool removePaksCache = true);
