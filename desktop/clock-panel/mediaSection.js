// SPDX-License-Identifier: GPL-2.0-or-later
import Atk from 'gi://Atk';
import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import St from 'gi://St';

import {MediaMessage} from 'resource:///org/gnome/shell/ui/messageList.js';

// Embedded art is common with local players. St can load the decoded bytes
// directly. GFile does not provide a readable stream for these data URIs.
const DATA_COVER = /^data:image\/(?:jpeg|jpg|png|webp|gif|avif);base64,/i;
const MAX_DATA_URI_LENGTH = 6 * 1024 * 1024;

function setControl(button, enabled, name) {
    button.reactive = enabled;
    button.can_focus = enabled;
    button.accessible_name = name;
    button.opacity = enabled ? 255 : 95;
}

// The stock view already watches MPRIS and handles owner changes. Give its
// player signals a dedicated destination while the panel owns the date menu.
export class MediaSection {
    constructor(view) {
        this.actor = new St.BoxLayout({
            orientation: Clutter.Orientation.VERTICAL,
            style_class: 'norvi-media-section',
            visible: false,
        });
        this._view = view;
        this._cards = new Map();
        this._available = [];
        this._preferred = null;
        this._current = null;
        if (!view?._mediaSource || !view._playerToMessage || !view._setupMpris)
            return;
        this._source = view._mediaSource;

        const sourceLine = new St.BoxLayout({style_class: 'norvi-media-source-line'});
        this._app = new St.Label({
            style_class: 'norvi-media-app', y_align: Clutter.ActorAlign.CENTER,
        });
        this._switchArrow = new St.Icon({
            icon_name: 'go-next-symbolic', y_align: Clutter.ActorAlign.CENTER,
            visible: false,
        });
        sourceLine.add_child(this._app);
        sourceLine.add_child(this._switchArrow);
        this._switch = new St.Button({
            style_class: 'norvi-media-source', child: sourceLine,
            x_align: Clutter.ActorAlign.START, can_focus: false, reactive: false,
        });
        this._switch.connect('clicked', () => {
            const next = this._available.indexOf(this._current) + 1;
            this._preferred = this._available[next % this._available.length];
            this._sync();
        });
        this._slot = new St.Bin({x_expand: true});
        this.actor.add_child(this._slot);

        this._source.disconnectObject(view);
        for (const player of [...view._playerToMessage.keys()])
            view._removePlayer(player);
        this._source.connectObject(
            'player-added', (_source, player) => this._add(player),
            'player-removed', (_source, player) => this._remove(player), this.actor);
        for (const player of this._source.players)
            this._add(player);
    }

    _add(player) {
        if (this._cards.has(player))
            return;
        const card = new MediaMessage(player);
        card.accessible_role = Atk.Role.PUSH_BUTTON;
        card._header.hide();
        card._icon.fallback_icon_name = 'audio-x-generic-symbolic';
        card._icon.y_align = Clutter.ActorAlign.CENTER;
        card.titleLabel.get_parent().y_align = Clutter.ActorAlign.CENTER;
        card._mediaControls.y_align = Clutter.ActorAlign.CENTER;
        // Keep presses on a disabled transport from activating the parent app.
        card._mediaControls.reactive = true;
        const keepDisabledPress = (controls, event) =>
            global.stage.get_event_actor(event) === controls ? Clutter.EVENT_STOP : Clutter.EVENT_PROPAGATE;
        card._mediaControls.connect('button-press-event', keepDisabledPress);
        card._mediaControls.connect('button-release-event', keepDisabledPress);
        card._playPauseButton.add_style_class_name('norvi-play-pause');
        this._cards.set(player, card);
        // MediaMessage owns the metadata, artwork, actions and the app's
        // visibility policy. Refresh our selection after it has updated them.
        player.connectObject('changed', () => this._sync(), card);
        card.connectObject('notify::visible', () => this._sync(), this.actor);
        this._sync();
    }

    _remove(player) {
        const card = this._cards.get(player);
        if (!card)
            return;
        this._cards.delete(player);
        this._sync();
        card.destroy();
    }

    _updateArtwork(card, uri) {
        if (!uri.startsWith('data:')) {
            this._artUri = null;
            this._artIcon = null;
            return;
        }
        if (uri !== this._artUri) {
            this._artUri = uri;
            const header = uri.length <= MAX_DATA_URI_LENGTH && uri.match(DATA_COVER);
            if (header) {
                const bytes = GLib.base64_decode(uri.slice(header[0].length));
                this._artIcon = new Gio.BytesIcon({bytes: new GLib.Bytes(bytes)});
            } else {
                this._artIcon = new Gio.ThemedIcon({name: 'audio-x-generic-symbolic'});
            }
        }
        if (card.icon !== this._artIcon)
            card.icon = this._artIcon;
    }

    _sync() {
        const available = [...this._cards.keys()].filter(player =>
            this._cards.get(player).visible && player._playerProxy &&
            (player.status === 'Playing' || player.status === 'Paused'));
        this._available = available;
        if (!available.includes(this._preferred))
            this._preferred = null;
        const playing = available.includes(this._current) && this._current.status === 'Playing'
            ? this._current : available.find(player => player.status === 'Playing');
        const player = this._preferred ?? playing ?? available[0] ?? null;
        this._current = player;
        const card = this._cards.get(player) ?? null;
        const switchHadFocus = this._switch.has_key_focus();
        const changedCard = this._slot.child !== card;
        if (changedCard) {
            this._switch.get_parent()?.remove_child(this._switch);
            this._slot.child = card;
            if (card)
                card.titleLabel.get_parent().add_child(this._switch);
        }
        this.actor.visible = !!card;
        if (!card) {
            this._artUri = null;
            this._artIcon = null;
            return;
        }
        this._updateArtwork(card, player.trackCoverUrl);
        const isPlaying = player.status === 'Playing';
        const multiplePlayers = available.length > 1;
        this._app.text = player.source.title || _('Media');
        const artists = player.trackArtists;
        const sourceIsArtist = artists.length === 1 &&
            artists[0].trim().toLocaleLowerCase() === this._app.text.trim().toLocaleLowerCase();
        card._bodyBin.visible = !sourceIsArtist;
        this._app.style_class = sourceIsArtist ? 'message-body' : 'norvi-media-app';
        this._switch.style_class = multiplePlayers
            ? 'norvi-media-source norvi-source-switch' : 'norvi-media-source';
        this._switchArrow.visible = multiplePlayers;
        this._switch.reactive = multiplePlayers;
        this._switch.can_focus = multiplePlayers;
        this._switch.accessible_role = multiplePlayers ? Atk.Role.PUSH_BUTTON : Atk.Role.LABEL;
        this._switch.accessible_name = multiplePlayers
            ? [_('Switch media player'), this._app.text].join(', ') : this._app.text;
        if (changedCard && switchHadFocus && multiplePlayers)
            this._switch.grab_key_focus();
        const credits = sourceIsArtist ? [this._app.text] : [...artists, this._app.text];
        card.accessible_name = [player.trackTitle, ...credits].filter(Boolean).join(', ');

        const proxy = player._playerProxy;
        // Some players omit these optional cached properties. Fall back to the
        // native Shell controls for those players.
        const controllable = proxy.get_cached_property('CanControl')?.unpack() ?? true;
        const canPause = proxy.get_cached_property('CanPause')?.unpack() ?? true;
        setControl(card._prevButton, controllable && player.canGoPrevious, _('Previous track'));
        setControl(card._playPauseButton, controllable && (isPlaying ? canPause : player.canPlay),
            isPlaying ? _('Pause') : _('Play'));
        setControl(card._nextButton, controllable && player.canGoNext, _('Next track'));
    }

    destroy() {
        if (this._source) {
            this._source.disconnectObject(this.actor);
            this._switch.destroy();
            this._slot.child = null;
            for (const card of this._cards.values()) {
                card.disconnectObject(this.actor);
                card.destroy();
            }
            this._cards.clear();
            this._view._setupMpris();
        }
        this.actor.destroy();
    }
}
