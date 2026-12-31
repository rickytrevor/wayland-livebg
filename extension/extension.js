// The overview hides all real windows (ours included) and paints its own
// backgrounds. All of those come from BackgroundManager, so put a live clone
// of the matching livebg window on top of each one. All rendering stays in the
// C program.
import Clutter from 'gi://Clutter';
import Cogl from 'gi://Cogl';
import GObject from 'gi://GObject';
import Meta from 'gi://Meta';
import Shell from 'gi://Shell';

import * as Background from 'resource:///org/gnome/shell/ui/background.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension, InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';

// Fills its parent without requesting any size: a plain clone asks for the full
// monitor size, which distorts the overview layout.
const PassiveClone = GObject.registerClass(
class LivebgPassiveClone extends Clutter.Clone {
    vfunc_get_preferred_width() {
        return [0, 0];
    }

    vfunc_get_preferred_height() {
        return [0, 0];
    }
});

// Follows the rounded corners GNOME gives the background underneath.
const RoundedClip = GObject.registerClass(
class LivebgRoundedClip extends Shell.GLSLEffect {
    _init(content, monitorIndex) {
        super._init();
        this._content = content;
        this._monitorIndex = monitorIndex;
        this._texture = this.get_uniform_location('texture_rect');
        this._bounds = this.get_uniform_location('bounds');
        this._radius = this.get_uniform_location('radius');
    }

    vfunc_build_pipeline() {
        this.add_glsl_snippet(Cogl.SnippetHook.FRAGMENT,
            'uniform vec4 texture_rect; uniform vec4 bounds; uniform float radius;',
            `if (radius > 0.0) {
                vec2 p = texture_rect.xy + cogl_tex_coord_in[0].xy * texture_rect.zw;
                vec2 half_size = bounds.zw * 0.5;
                vec2 q = abs(p - bounds.xy - half_size) - half_size + radius;
                float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
                cogl_color_out *= clamp(0.5 - d / max(fwidth(d), 0.0001), 0.0, 1.0);
            }`, false);
    }

    vfunc_paint_target(node, paintContext) {
        // Same rectangle WorkspaceBackground uses; the content's own copy of it
        // is not readable from JS.
        const monitor = Main.layoutManager.monitors[this._monitorIndex];
        const volume = this.actor.get_paint_volume();
        if (monitor && volume && this.actor.width && this.actor.height) {
            const area = Main.layoutManager.getWorkAreaForMonitor(this._monitorIndex);
            // The texture covers the clone's paint volume, which has a margin
            // around it. Express it in monitor pixels, like the bounds.
            const origin = volume.get_origin();
            const sx = monitor.width / this.actor.width;
            const sy = monitor.height / this.actor.height;
            this.set_uniform_float(this._texture, 4, [
                origin.x * sx, origin.y * sy,
                volume.get_width() * sx, volume.get_height() * sy,
            ]);
            this.set_uniform_float(this._bounds, 4,
                [area.x - monitor.x, area.y - monitor.y, area.width, area.height]);
        }
        this.set_uniform_float(this._radius, 1, [this._content.rounded_clip_radius]);
        super.vfunc_paint_target(node, paintContext);
    }
});

export default class LivebgExtension extends Extension {
    enable() {
        this._hosts = new Map(); // background actor -> {monitor, clone, probe}
        this._injections = new InjectionManager();

        const ext = this;
        this._injections.overrideMethod(Background.BackgroundManager.prototype,
            '_createBackgroundActor', original => function () {
                const actor = original.call(this);
                // The real desktop already has the real window on top of it.
                if (this._container !== Main.layoutManager._backgroundGroup)
                    ext._addHost(actor, this._monitorIndex);
                return actor;
            });

        global.window_manager.connectObject(
            'map', (_wm, actor) => this._windowMapped(actor), this);
        global.get_window_actors().forEach(a => this._windowMapped(a));
    }

    disable() {
        global.window_manager.disconnectObject(this);
        global.get_window_actors().forEach(a => a.disconnectObject(this));
        this._injections.clear();
        this._injections = null;
        for (const [actor, host] of this._hosts) {
            actor.disconnectObject(this);
            host.clone?.destroy();
            host.probe?.destroy();
        }
        this._hosts = null;
    }

    _isLivebg(actor) {
        const win = actor.meta_window;
        return win?.window_type === Meta.WindowType.DESKTOP &&
            ['livebg', 'livebg-probe'].includes(win.get_wm_class());
    }

    _windowMapped(actor) {
        if (!this._isLivebg(actor))
            return;
        actor.connectObject('destroy', () => this._syncAll(actor), this);
        this._syncAll();
    }

    _addHost(actor, monitor) {
        const host = {monitor, clone: null, probe: null};
        this._hosts.set(actor, host);
        actor.connectObject('destroy', () => this._hosts.delete(actor), this);
        this._sync(actor, host);
    }

    _syncAll(dying = null) {
        for (const [actor, host] of this._hosts)
            this._sync(actor, host, dying);
    }

    _sync(actor, host, dying = null) {
        const find = name => global.get_window_actors().find(a => a !== dying &&
            this._isLivebg(a) && a.meta_window.get_wm_class() === name &&
            a.meta_window.get_monitor() === host.monitor);

        this._setClone(actor, host, 'clone', find('livebg'),
            clone => clone.add_effect(new RoundedClip(actor.content, host.monitor)));
        // livebg stops drawing when its probe window cannot be seen. A clone,
        // even an invisible one, makes the probe count as visible here.
        this._setClone(actor, host, 'probe', find('livebg-probe'),
            clone => (clone.opacity = 0));
    }

    _setClone(actor, host, key, source, setup) {
        if (host[key] && host[key].source === source)
            return;
        host[key]?.destroy();
        host[key] = null;
        if (!source)
            return;

        host[key] = new PassiveClone({source, x_expand: true, y_expand: true});
        setup(host[key]);
        if (!(actor.layout_manager instanceof Clutter.BinLayout))
            actor.layout_manager = new Clutter.BinLayout();
        actor.add_child(host[key]);
    }
}
