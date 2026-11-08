// Top-bar icon for audio-manager. The background process
// (`audio-manager --tray`) owns the state and the menu; this extension
// only draws the icon and handles input:
//   left click   → open the terminal UI, bring it to the front, or close it
//   right click  → menu
//   middle click → mute / unmute the default output
//   scroll       → default output volume
import GObject from 'gi://GObject';
import Gio from 'gi://Gio';
import St from 'gi://St';
import Clutter from 'gi://Clutter';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

const BUS_NAME = 'io.github.audio_manager.Tray';
const OBJECT_PATH = '/io/github/audio_manager/Tray';
const WINDOW_TITLE = 'Audio Manager';

const TrayIface = `
<node>
  <interface name="io.github.audio_manager.Tray">
    <property name="IconName" type="s" access="read"/>
    <method name="Open"/>
    <method name="CloseUi"/>
    <method name="GetMenu"><arg type="a(usu)" direction="out"/></method>
    <method name="ActivateMenu"><arg type="u" direction="in"/></method>
    <method name="Scroll"><arg type="i" direction="in"/></method>
    <method name="ToggleMute"/>
  </interface>
</node>`;
const TrayProxy = Gio.DBusProxy.makeProxyWrapper(TrayIface);

const SEPARATOR = 1 << 0;
const DISABLED = 1 << 1;
const CHECK = 1 << 2;
const CHECKED = 1 << 3;

const Indicator = GObject.registerClass(
class Indicator extends PanelMenu.Button {
    _init(proxy) {
        super._init(0.0, 'Audio Manager', false);
        this._proxy = proxy;
        this._icon = new St.Icon({style_class: 'system-status-icon'});
        this.add_child(this._icon);
        this._propsId = proxy.connect('g-properties-changed', () => this._sync());
        this._scrollAcc = 0;
        this._sync();
    }

    _sync() {
        this._icon.icon_name = this._proxy.IconName || 'audio-volume-muted-symbolic';
    }

    vfunc_event(event) {
        if (event.type() === Clutter.EventType.SCROLL)
            return this._scroll(event);
        if (event.type() !== Clutter.EventType.BUTTON_PRESS)
            return Clutter.EVENT_PROPAGATE;

        if (event.get_button() === Clutter.BUTTON_PRIMARY)
            this._toggleWindow();
        else if (event.get_button() === Clutter.BUTTON_SECONDARY)
            this._toggleMenu();
        else if (event.get_button() === Clutter.BUTTON_MIDDLE)
            this._proxy.ToggleMuteAsync().catch(logError);
        return Clutter.EVENT_STOP;
    }

    _scroll(event) {
        const dir = event.get_scroll_direction();
        if (dir === Clutter.ScrollDirection.UP) {
            this._proxy.ScrollAsync(1).catch(logError);
        } else if (dir === Clutter.ScrollDirection.DOWN) {
            this._proxy.ScrollAsync(-1).catch(logError);
        } else if (dir === Clutter.ScrollDirection.SMOOTH) {
            // touchpads send many small deltas: one step per scrolled unit
            const [, dy] = event.get_scroll_delta();
            this._scrollAcc += dy;
            while (Math.abs(this._scrollAcc) >= 1) {
                const step = this._scrollAcc < 0 ? 1 : -1;
                this._scrollAcc += step;
                this._proxy.ScrollAsync(step).catch(logError);
            }
        }
        return Clutter.EVENT_STOP;
    }

    _findWindow() {
        return global.get_window_actors()
            .map(actor => actor.meta_window)
            .find(win => win.get_title() === WINDOW_TITLE);
    }

    _toggleWindow() {
        this.menu.close();
        const win = this._findWindow();
        if (!win)
            this._proxy.OpenAsync().catch(logError);
        else if (global.display.focus_window === win && !win.minimized)
            this._proxy.CloseUiAsync().catch(logError);
        else
            Main.activateWindow(win);
    }

    async _toggleMenu() {
        if (this.menu.isOpen) {
            this.menu.close();
            return;
        }
        try {
            const [items] = await this._proxy.GetMenuAsync();
            this._fillMenu(items);
            this.menu.open();
        } catch (e) {
            logError(e);
        }
    }

    _fillMenu(items) {
        this.menu.removeAll();
        for (const [id, label, flags] of items) {
            if (flags & SEPARATOR) {
                this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());
                continue;
            }
            let item;
            if (flags & CHECK) {
                item = new PopupMenu.PopupSwitchMenuItem(label, !!(flags & CHECKED));
                item.connect('toggled', () => this._activate(id));
            } else {
                item = new PopupMenu.PopupMenuItem(label);
                item.connect('activate', () => this._activate(id));
            }
            item.setSensitive(!(flags & DISABLED));
            this.menu.addMenuItem(item);
        }
    }

    _activate(id) {
        this._proxy.ActivateMenuAsync(id).catch(logError);
    }

    destroy() {
        this._proxy.disconnect(this._propsId);
        super.destroy();
    }
});

export default class AudioManagerExtension extends Extension {
    enable() {
        this._watchId = Gio.bus_watch_name(Gio.BusType.SESSION, BUS_NAME,
            Gio.BusNameWatcherFlags.NONE,
            () => this._show(),
            () => this._hide());
    }

    disable() {
        Gio.bus_unwatch_name(this._watchId);
        this._watchId = 0;
        this._hide();
    }

    _show() {
        this._hide();
        // the proxy arrives asynchronously: if the tray vanished, reappeared or
        // the extension was disabled meanwhile, this callback is stale
        const generation = this._generation;
        new TrayProxy(Gio.DBus.session, BUS_NAME, OBJECT_PATH, (proxy, error) => {
            if (error) {
                logError(error);
                return;
            }
            if (!this._watchId || generation !== this._generation)
                return;
            this._indicator = new Indicator(proxy);
            Main.panel.addToStatusArea(this.uuid, this._indicator);
        });
    }

    _hide() {
        this._generation = (this._generation ?? 0) + 1;
        this._indicator?.destroy();
        this._indicator = null;
    }
}
