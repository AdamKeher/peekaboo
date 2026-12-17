#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "../TextureManager.h"

namespace adm::core {
class EmulatorStateStore;
}

namespace adm::ui {

/**
 * @brief The Save States window: every snapshot the state store knows, with its picture.
 *
 * The nine quick slots come first, filled or not, then the named snapshots newest first. The
 * highlighted row's picture and details sit under the table with what can be done to it: load,
 * save over it, delete it, or save the machine under a new name. Everything stays visible and
 * is disabled while there is no machine to save or restore.
 *
 * The window only reads the store; saving, loading and deleting go through the callbacks, so
 * the checks (core build, mounted document) and the side effects stay with Application.
 */
class SaveStatesView
{
public:
    explicit SaveStatesView(core::EmulatorStateStore* store);
    ~SaveStatesView();

    void Open() { m_isOpen = true; }
    bool IsOpen() const { return m_isOpen; }
    bool* GetOpenStatePtr() { return &m_isOpen; }

    void SetMachineRunning(bool running) { m_running = running; }
    // The result of the last action, shown under the details. Empty clears it.
    void SetStatus(std::string text, bool error)
    {
        m_status = std::move(text);
        m_statusError = error;
    }
    // Selects a row, e.g. the slot a hotkey just saved to.
    void Select(const std::string& name) { m_selected = name; }

    void Draw();

    // Each returns an error message, empty on success. A save that worked may still carry a
    // caveat in `warning`.
    std::function<std::string(const std::string& name, std::string& warning)> onSave;
    std::function<std::string(const std::string& name)> onLoad;
    std::function<std::string(const std::string& name)> onDelete;

private:
    struct Picture
    {
        std::string created; // the snapshot it shows; a re-save under the name replaces it
        GLuint texture = 0;
        int w = 0;
        int h = 0;
    };
    const Picture* PictureFor(const std::string& name, const std::string& created, bool has);
    void Run(const char* verb, const std::function<std::string(const std::string&)>& fn,
             const std::string& name);
    void Save(const std::string& name);

    core::EmulatorStateStore* m_store;
    TextureManager m_textures;
    std::map<std::string, Picture> m_pictures;
    uint64_t m_picturesGeneration = UINT64_MAX;
    bool m_isOpen = false;
    bool m_running = false;
    std::string m_selected = "slot1";
    char m_newName[65] = "";
    std::string m_status;
    bool m_statusError = false;
    std::string m_pendingDelete;
};

} // namespace adm::ui
