#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct Card {
    std::wstring id, parentId, title, project, agent=L"Codex", state, activity, progress;
    int64_t updatedAt=0;
};
struct Snapshot {
    std::vector<Card> cards;
    std::wstring notice;
    bool error=false;
};
class Observer {
public:
    Observer();
    ~Observer();
    Snapshot read(bool includeProgress);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

struct Material {
    bool dark=false, solid=false, acrylic=false, highContrast=false, animate=true;
};
Material applyMaterial(HWND window, int theme);
unsigned char tintAlpha(const Material& m, int transparency);

struct App {
    HWND hwnd=nullptr;
    int dpi=96;
    bool pinned=false, demo=false, progress=false, edge=true, left=false, cached=false;
    int theme=0, transparency=16;
    Material material;
    Snapshot data;
};

// Native host owns the single window, the tray and the worker.
void hidePanel(App&);
void pinPanel(App&,bool);
void resizePanel(App&,int widthDip,int heightDip);
void requestData(App&);
void optionsChanged(App&);

// UI state stays on the main thread. Prefs never include conversation data.
void loadOptions(App&);
void saveOptions(const App&);
void refreshUI(App&,bool animate=false);
void openSettings(App&);
void shownUI(App&);
void hiddenUI(App&);
bool handleUI(App&,UINT,WPARAM,LPARAM,LRESULT&);
Snapshot sampleData();
int diagnosticMode(const std::vector<std::wstring>& args);
