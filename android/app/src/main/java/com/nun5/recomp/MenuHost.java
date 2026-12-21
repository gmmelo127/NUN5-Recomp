package com.nun5.recomp;

/** Host callbacks for the shared translucent Recomp Settings overlay. */
interface MenuHost {
    boolean isInGame();
    void applyMenuSettings();
    int maxScreenUpscaleForMenu();
    void saveState();
    void loadState();
    void openSaveStates();
    void importPs2Save();
    void addIso();
    void addJapaneseIso();
    boolean hasNtscOverlay();
    boolean hasGame();
    void deleteGame();
    void toggleTouchEditing();
    boolean isTouchEditing();
    void selectGamepad(int player);
    void remapGamepad(int player);
    void closeRecompMenu();
    void clearDeviceCache();
    void closeGame();
}
