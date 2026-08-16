#pragma once
// The application icon, drawn rather than shipped.
//
// A PNG would have to be found at runtime, which means an install path, which
// means the icon is missing in a build tree and in anything that runs the binary
// from somewhere unexpected. Twenty lines of QPainter always work and scale to
// whatever the tray asks for.

#include <QIcon>
#include <QImage>

namespace siphon::gui {

// `progress` in [0,1] draws a ring around the glyph; negative draws none. The
// tray uses it so the icon itself shows how far along the machine is.
QIcon appIcon(double progress = -1.0);

// One size, as an image. What the installer writes out for the .desktop entry:
// the icon is drawn rather than shipped, so something has to put it on disk.
QImage appIconImage(int size, double progress = -1.0);

}  // namespace siphon::gui
