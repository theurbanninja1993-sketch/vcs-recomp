#ifndef PS2_DEBUG_PANEL_H
#define PS2_DEBUG_PANEL_H

class PS2Runtime;

class PS2DebugPanel
{
public:
    void initialize();
    void shutdown();
    void draw(PS2Runtime &runtime);

    bool isVisible() const { return m_visible; }
    void setVisible(bool visible) { m_visible = visible; }
    void toggleVisible() { m_visible = !m_visible; }

private:
    void drawDebugger(PS2Runtime &runtime);
    void drawSettingsMenu(PS2Runtime &runtime);
    void drawSettingsHint();
    // The pages of the settings menu; true when a setting was changed.
    bool drawDisplayPage();
    bool drawGraphicsPage();
    bool drawGamepadPage();
    bool drawPadActions(int context);
    bool drawKeyboardPage();
    bool drawGameplayPage();
    bool drawModsPage();
    bool drawMusicPage();
    bool drawCheatsPage();
    bool drawAchievementsPage(PS2Runtime &runtime);
    bool drawReportPage();

    // Key rebinding in progress (Keyboard tab): action and slot, -1 = none.
    int m_captureAction = -1;
    int m_captureSlot = 0;
    // The same for a controller button: context and PS2 button (the action).
    int m_padCaptureContext = -1;
    int m_padCaptureAction = 0;
    uint32_t m_padCaptureDown = 0; // host buttons down in the frame before
    bool m_menuShown = false; // the settings menu was drawn in the frame before
    bool m_menuBusy = false;  // ...with a list or a question open
    int m_menuPage = -1;      // -1: the title page
    int m_menuTab = 0;        // L1/R1 switch tabs
    bool m_initialized = false;
    bool m_visible = false; // F1
    bool m_showRegisters = true;
    unsigned int m_memoryAddress = 0x00100000u;
    unsigned int m_memoryBytes = 0x100u;
};

#endif // PS2_DEBUG_PANEL_H
