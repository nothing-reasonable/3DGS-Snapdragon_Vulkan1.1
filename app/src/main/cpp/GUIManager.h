#ifndef GUIMANAGER_H
#define GUIMANAGER_H
#include <unordered_map>
#include <vector>
#include <string>
#include <memory>

class GUIManager {
public:
    // Screen rectangle of an on-screen button (pixels, top-left origin).
    struct ButtonRect {
        float x, y, width, height;
        bool contains(float px, float py) const {
            return px >= x && px <= x + width && py >= y && py <= y + height;
        }
    };

    // Layout of the two bottom buttons, shared by the GUI (drawing) and the
    // touch handler (hit testing) so they always agree. Side by side with a
    // gap, centered, and narrower on small screens so they never overlap.
    static void bottomButtonRects(float screenWidth, float screenHeight,
                                  ButtonRect& resolutionButton, ButtonRect& sceneButton);

    GUIManager();

    static void init();

    void buildGui();

    static void pushTextMetric(const std::string& name, float value);

    static void pushMetric(const std::string& name, float value);

    static void pushMetric(const std::unordered_map<std::string, float>& name);

    static bool wantCaptureMouse();

    static bool wantCaptureKeyboard();

    bool mouseCapture = false;
    bool useHalfResolution = false; // Default to full resolution
    bool showMetrics = true;

};

#endif //GUIMANAGER_H