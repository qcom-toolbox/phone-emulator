"""What the app does differently on macOS: see-through window, sharp pictures.

Needs Tk 9, Pillow, pyobjc-framework-Cocoa and pyobjc-framework-Quartz.
"""
import atexit, tkinter as tk

import objc
from AppKit import (NSAlternateKeyMask, NSApp, NSAttributedString, NSColor,
                    NSControlKeyMask, NSCursor, NSEvent, NSFlagsChangedMask,
                    NSFont, NSFontAttributeName, NSLeftMouseDraggedMask,
                    NSMakeRect, NSMouseMovedMask, NSOtherMouseDraggedMask,
                    NSRightMouseDraggedMask, NSScreen,
                    NSStringDrawingUsesLineFragmentOrigin, NSView,
                    NSWindowAbove)
from Foundation import NSBundle, NSData
from Quartz import (CALayer, CATextLayer, CATransaction,
                    CGAssociateMouseAndMouseCursorPosition,
                    CGColorSpaceCreateWithName, CGDataProviderCreateWithCFData,
                    CGImageCreate, CGWarpMouseCursorPosition,
                    kCGColorSpaceSRGB, kCGImageAlphaLast,
                    kCGImageAlphaNone, kCGRenderingIntentDefault)

SCALE = 2               # Pixels for each point on a Retina display


class Button(tk.Label):
    """Tk's own buttons on macOS ignore their colours"""

    def __init__(self, parent, command=None, **options):
        self.command, self.popup = command, None
        super().__init__(parent, **{"padx": 10, "pady": 4, **options})
        self.bind("<Enter>", lambda e: self.light(True))
        self.bind("<Leave>", lambda e: self.light(False))
        self.bind("<ButtonRelease-1>", self.click)

    def configure(self, cnf=None, **options):
        if cnf is None and not options:
            return super().configure()
        if isinstance(cnf, str):
            return super().configure(cnf)
        options = {**(cnf or {}), **options}
        self.command = options.pop("command", self.command)
        self.popup = options.pop("menu", self.popup)
        return super().configure(**options) if options else None

    config = configure

    def light(self, on):
        if str(self["state"]) != "disabled":
            super().configure(state="active" if on else "normal")

    def click(self, e):
        inside = (0 <= e.x < self.winfo_width() and
                  0 <= e.y < self.winfo_height())
        if inside and str(self["state"]) != "disabled" and self.command:
            self.command()


class Menubutton(Button):
    def __init__(self, parent, **options):
        super().__init__(parent, **options)
        self.command = lambda: self.popup.tk_popup(
            self.winfo_rootx(), self.winfo_rooty() + self.winfo_height())


def prepare(title):
    """Before the first window"""
    NSBundle.mainBundle().infoDictionary()["CFBundleName"] = title
    tk.Button, tk.Menubutton = Button, Menubutton


def window(root, close):
    """For each main window: font sizes as elsewhere, and the menu's Quit"""
    root.tk.call("tk", "scaling", 96 / 72)
    root.createcommand("::tk::mac::Quit", close)
    root.createcommand("::tk::mac::ReopenApplication", root.deiconify)


class Pane(NSView):
    """Lies on the canvas, but the mouse goes through"""

    def hitTest_(self, point):
        return None

    def isFlipped(self):    # Count from the top, like Tk
        return True


def picture(image):
    w, h = image.size
    alpha = image.mode == "RGBA"
    n = 4 if alpha else 3
    data = image.tobytes()
    return CGImageCreate(
        w, h, 8, 8 * n, w * n, CGColorSpaceCreateWithName(kCGColorSpaceSRGB),
        kCGImageAlphaLast if alpha else kCGImageAlphaNone,
        CGDataProviderCreateWithCFData(
            NSData.dataWithBytes_length_(data, len(data))),
        None, True, kCGRenderingIntentDefault)


class still:
    """Changes to layers at once, not as an animation"""

    def __enter__(self):
        CATransaction.begin()
        CATransaction.setDisableActions_(True)

    def __exit__(self, *exc):
        CATransaction.commit()


class Glass:
    """All that is seen of the phone's window, drawn by macOS.

    Tk 9 paints what should be see-through black. So its own view is invisible
    and only takes the mouse and the keys; this one lies over it.
    """

    def __init__(self, root):
        root.attributes("-stylemask", ("miniaturizable",))
        root.attributes("-transparent", True)
        name, mark = root.title(), f"redmi2-{id(self)}"
        root.title(mark)
        root.update()
        self.window = next(w for w in NSApp.windows() if w.title() == mark)
        root.title(name)
        self.pane = Pane.alloc().initWithFrame_(NSMakeRect(0, 0, 1, 1))
        top = CALayer.layer()
        self.pane.setLayer_(top)
        self.pane.setWantsLayer_(True)
        self.body, self.screen = CALayer.layer(), CALayer.layer()
        self.buttons = CALayer.layer()
        self.back, self.text = CALayer.layer(), CATextLayer.layer()
        self.back.setBackgroundColor_(NSColor.colorWithSRGBRed_green_blue_alpha_(
            .15, .16, .18, .94).CGColor())
        self.back.setCornerRadius_(8)
        self.text.setWrapped_(True)
        self.text.setAlignmentMode_("center")
        self.text.setContentsScale_(SCALE)
        self.text.setForegroundColor_(NSColor.whiteColor().CGColor())
        for layer in (self.buttons, self.body, self.screen, self.back,
                      self.text):
            top.addSublayer_(layer)
        self.screen.setBackgroundColor_(NSColor.blackColor().CGColor())
        view = self.window.contentView()
        view.setAlphaValue_(0)
        view.superview().addSubview_positioned_relativeTo_(
            self.pane, NSWindowAbove, view)
        self.window.setOpaque_(False)
        self.window.setBackgroundColor_(NSColor.clearColor())
        self.window.setHasShadow_(True)
        self._captured = False
        self._hidden = False
        self._monitor = None
        atexit.register(self.capture, False)

    def place(self, body, width, height, box, overlay=False):
        """A body of width x height points, and where its display is.

        With overlay=True, body (a real phone frame with a see-through screen
        cutout) sits above the screen so its corners and notch mask the display.
        """
        x0, y0, x1, y1 = box
        self.pane.setFrame_(self.window.contentView().frame())
        with still():
            if overlay:
                self.screen.setZPosition_(0)
                self.body.setZPosition_(1)
                self.buttons.setZPosition_(2)
                self.back.setZPosition_(3)
                self.text.setZPosition_(4)
            else:
                self.buttons.setZPosition_(0)
                self.body.setZPosition_(1)
                self.screen.setZPosition_(2)
                self.back.setZPosition_(3)
                self.text.setZPosition_(4)
            self.body.setFrame_(NSMakeRect(0, 0, width, height))
            self.body.setContents_(picture(body))
            self.screen.setFrame_(NSMakeRect(x0, y0, x1 - x0, y1 - y0))
        self.box = box
        self.window.invalidateShadow()

    def press(self, image):
        """The buttons at the side and the tools, as large as the window"""
        w, h = image.size
        with still():
            self.buttons.setFrame_(NSMakeRect(0, 0, w / SCALE, h / SCALE))
            self.buttons.setContents_(picture(image))

    def show(self, image):
        with still():
            self.screen.setContents_(picture(image) if image else None)

    def say(self, text, size):
        with still():
            for layer in self.back, self.text:
                layer.setHidden_(not text)
            if not text:
                return
            x0, y0, x1, y1 = self.box
            font = NSFont.systemFontOfSize_(size)
            wide = (x1 - x0) * 0.86
            need = NSAttributedString.alloc().initWithString_attributes_(
                text, {NSFontAttributeName: font}
            ).boundingRectWithSize_options_(
                (wide, 1000), NSStringDrawingUsesLineFragmentOrigin).size
            w, h = min(need.width + 4, wide), need.height + 2
            x, y = (x0 + x1 - w) / 2, y1 - h - size * 1.6
            self.text.setFont_(font)
            self.text.setFontSize_(size)
            self.text.setString_(text)
            self.text.setFrame_(NSMakeRect(x, y, w, h))
            self.back.setFrame_(NSMakeRect(x - 10, y - 7, w + 20, h + 14))

    def minimize(self):
        self.capture(False)
        self.window.miniaturize_(None)

    def capture(self, on, on_delta=None, on_release=None):
        """Lock the pointer inside the phone screen and stream raw deltas"""
        on = bool(on)
        if not on:
            self._captured = False
            if self._monitor is not None:
                NSEvent.removeMonitor_(self._monitor)
                self._monitor = None
            if self._hidden:
                self._hidden = False
                CGAssociateMouseAndMouseCursorPosition(True)
                NSCursor.unhide()
            return
        if self._captured:
            return
        x0, y0, x1, y1 = self.box
        wf = self.window.frame()
        screens = NSScreen.screens()
        top_h = screens[0].frame().size.height if screens else 0
        gx = wf.origin.x + (x0 + x1) / 2
        gy = top_h - (wf.origin.y + wf.size.height) + (y0 + y1) / 2
        CGWarpMouseCursorPosition((gx, gy))
        CGAssociateMouseAndMouseCursorPosition(False)
        NSCursor.hide()
        self._hidden = True
        self._captured = True
        mask = (NSMouseMovedMask | NSLeftMouseDraggedMask |
                NSRightMouseDraggedMask | NSOtherMouseDraggedMask |
                NSFlagsChangedMask)
        release_mask = NSControlKeyMask | NSAlternateKeyMask

        def handle(event):
            if not self._captured:
                return event
            if event.type() == 12:      # NSEventTypeFlagsChanged
                if (event.modifierFlags() & release_mask) == release_mask:
                    self._captured = False
                    if self._hidden:
                        self._hidden = False
                        CGAssociateMouseAndMouseCursorPosition(True)
                        NSCursor.unhide()
                    if on_release:
                        on_release()
                return event
            dx, dy = event.deltaX(), event.deltaY()
            if (dx or dy) and on_delta:
                on_delta(dx, dy)
            return event

        self._monitor = (
            NSEvent.addLocalMonitorForEventsMatchingMask_handler_(
                mask, handle))
