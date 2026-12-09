#pragma once
#include <wx/wx.h>
#include <functional>
#include "MainFrame.h"   // for SprueEditTool (declared next to TransformMode)

// =============================================================================
// SprueEditToolbar - floating overlay toolbar for the Edit Sprue environment.
//
// A trimmed sibling of VentEditToolbar: one self-painted child window over the
// GL canvas, no nested native controls, every control a hit-tested owner-drawn
// cell (keeps it to one HWND over the wxGLCanvas). Same rounded-window shaping
// and top-centre pinning as VentEditToolbar; the two never show at once (their
// TransformModes are mutually exclusive), so they can share the canvas's
// top-centre slot.
//
// It carries one cell for now:
//   [ Move ]
//
//   Move    - drag the endpoint of a RADIAL sprue on the parting plane (or a
//             movable perimeter / top-plane injection point). Disabled (greyed)
//             for a fixed axial sprue, since moving an axial endpoint would
//             compromise demolding.
//
// Choosing the injection point is not part of this environment: it's the
// Sprues card's "Select Injection Point" button (TransformMode::
// SelectInjectionPoint).
//
// Like VentEditToolbar it is dumb about state: the owner (MainFrame) pushes
// display state in via Configure() and receives intent out through m_onTool.
// Visibility is the owner's job.
// =============================================================================
class SprueEditToolbar : public wxPanel
{
public:
    explicit SprueEditToolbar(wxWindow* parent);

    // Push display state from the owner.
    //   canMove   - the placed sprue has a movable handle (gates the Move cell).
    //   hasSprue  - a sprue is placed (header status).
    //   radial    - its injection point is radial (header status).
    //   tool      - the active sub-tool (drives the pressed/active look).
    // Triggers a repaint.
    void Configure(bool canMove, bool hasSprue, bool radial, SprueEditTool tool);

    // Intent callback (set by the owner): fired when a usable cell is clicked.
    void SetOnTool(std::function<void(SprueEditTool)> cb) { m_onTool = std::move(cb); }

private:
    enum Cell { CELL_NONE, CELL_MOVE };

    void OnPaint(wxPaintEvent&);
    void OnLeftDown(wxMouseEvent&);
    void OnMotion(wxMouseEvent&);
    void OnLeave(wxMouseEvent&);
    void OnSize(wxSizeEvent&);

    void LayoutCells();
    void ApplyRoundedShape();          // clip the HWND to the drawn card outline
    Cell HitTest(const wxPoint& p) const;
    bool CellEnabled(Cell c) const;

    // Geometry (recomputed in LayoutCells)
    wxRect m_rMove;

    // Display state
    bool          m_canMove  = false;
    bool          m_hasSprue = false;
    bool          m_radial   = false;
    SprueEditTool m_tool     = SprueEditTool::Move;

    Cell m_hover = CELL_NONE;

    std::function<void(SprueEditTool)> m_onTool;
};
