#pragma once
#include <wx/wx.h>
#include <wx/listctrl.h>
#include <optional>
#include "FixtureFile.h"
#include "MachineDialogs.h"   // LibraryFilterPanel, LibraryFixture

class StartupDialog : public wxDialog
{
public:
    // `machine`: the loaded machine, or null. With one, the default sort
    // ("Recommended first") puts its recommended fixtures first, then fixtures
    // from the same manufacturer, then the rest (the built-in boxes lead that
    // last group), and a Machine column says which group each row is in.
    // The sidebar on the left also sorts by Name or Manufacturer and filters
    // by manufacturer.
    explicit StartupDialog(wxWindow* parent, const MachineConfiguration* machine = nullptr);
    FixtureDefinition GetFixture() const { return m_fixture; }

    void PreSelectFixture(const std::string& path);

private:
    void ScanFixturesFolder();   // reads the library, then Populate()
    void Populate();             // list rows from m_library, the filter and the sort

    // The sidebar's Sort by choices (Recommended only with a machine loaded).
    enum class Order { Recommended, Name, Manufacturer };
    Order GetOrder() const;
    void OnListSelect(wxListEvent& evt);
    void OnListDoubleClick(wxListEvent& evt);
    void OnNewFixture(wxCommandEvent&);

    // "Edit Fixture...": reopen the selected library fixture in the Fixture
    // Editor with all its settings (FixtureEditor::LoadFixtureForEditing).
    // Only for a saved fixture — the built-in boxes are set in their own
    // dialog — so the button reads disabled otherwise (UpdateEditButton).
    void OnEditFixture(wxCommandEvent&);

    // "Delete Fixture" (red): after a confirm, removes the selected library
    // fixture's .fixture file and rescans. The mould-half STEP files it
    // points at are left alone. Saved fixtures only, like Edit.
    void OnDeleteFixture(wxCommandEvent&);

    // Edit + Delete read disabled unless a saved fixture is selected.
    void UpdateEditButton();
    bool HasSavedFixture() const;

    // After the editor saves (new or edited): rescan the library and select
    // the saved file, so its preview — and what Select applies — is current.
    void RescanAndSelect(const std::string& savedPath);
    void OnOK(wxCommandEvent&);

    // Shared confirm path for the Select button and list double-click. Rejects
    // an empty selection, and for a procedural (Parametric / Dynamic) row opens
    // ProceduralFixtureDialog to collect dimensions/clearances before accepting
    // — cancelling that dialog leaves the picker open. Ends the dialog with
    // wxID_OK once a valid fixture (library or procedural) is ready.
    void AcceptSelection();

    // Frameless drag handling — the custom title row stands in for the
    // missing system title bar so the user can still move the window.
    // wxMouseCaptureLost is required: wxWidgets asserts in debug builds if
    // a capture is silently abandoned (e.g. via Alt+Tab).
    void OnTitleMouseDown(wxMouseEvent&);
    void OnTitleMouseUp(wxMouseEvent&);
    void OnTitleMouseMove(wxMouseEvent&);
    void OnTitleCaptureLost(wxMouseCaptureLostEvent&);

    void RefreshPreview();

    // How a library fixture relates to the machine (see the constructor).
    enum class Fit { Recommended, SameMaker, Other };
    Fit FitOf(const FixtureDefinition& def) const;

    wxPanel* m_titleRow = nullptr;
    wxListCtrl* m_list = nullptr;
    wxStaticText* m_lblMaker = nullptr;
    wxStaticText* m_lblModelA = nullptr;
    wxStaticText* m_lblModelB = nullptr;
    class LinksBox* m_linksBox = nullptr;   // the selected fixture's links, beside the card

    std::optional<MachineConfiguration> m_machine;   // see the constructor

    LibraryFilterPanel*         m_filter = nullptr;
    std::vector<LibraryFixture> m_library;            // the fixture library, by name
    bool                        m_haveFolder = true;  // fixtures folder exists

    // Fixtures folder is computed once at construction (sibling 'fixtures/'
    // directory next to the executable) and no longer surfaced in the UI.
    // ScanFixturesFolder() still consumes it; if folder-switching needs to
    // come back, expose it via app settings rather than the inline Browse
    // row the prototype dropped.
    std::string              m_fixturesFolder;
    std::vector<std::string> m_fixturePaths;   // parallel to list items
    FixtureDefinition        m_fixture;

    // Drag-to-move state for the frameless title row. m_dragOffset is the
    // screen-space offset from the dialog's top-left to where the user
    // clicked, captured at MouseDown and held constant for the drag.
    wxPoint m_dragOffset;
    bool    m_dragging = false;

    class RoundedButton* m_btnEdit = nullptr;     // "Edit Fixture..."
    class RoundedButton* m_btnDelete = nullptr;   // "Delete Fixture"

    enum { ID_NewFixture = wxID_HIGHEST + 300, ID_Cancel, ID_EditFixture, ID_DeleteFixture };
};
