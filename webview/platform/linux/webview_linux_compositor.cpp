// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/platform/linux/webview_linux_compositor.h"

#include "base/platform/linux/base_linux_xdp_utilities.h"
#include "base/call_delayed.h"
#include "base/event_filter.h"
#include "base/flat_map.h"
#include "base/flat_set.h"
#include "base/invoke_queued.h"
#include "base/qt_signal_producer.h"
#include "base/unique_qptr.h"
#include "base/weak_ptr.h"
#include "ui/gl/gl_image.h"
#include "ui/gl/gl_surface.h"
#include "ui/platform/ui_platform_utility.h"
#include "ui/style/style_core_scale.h"
#include "ui/painter.h"
#include "ui/rp_widget.h"
#include "ui/ui_frame_requester.h"
#include "webview/platform/linux/webview_linux_data_device.h"

#include <QtCore/QMimeData>
#include <QtGui/QCursor>
#include <QtGui/QDrag>
#include <QtGui/QGuiApplication>
#include <QtGui/QOpenGLContext>
#include <QtGui/QScreen>
#include <QtOpenGL/QOpenGLFramebufferObject>
#include <QtOpenGL/QOpenGLTexture>
#include <QtOpenGL/QOpenGLTextureBlitter>
#include <QtOpenGLWidgets/QOpenGLWidget>
#include <QtWaylandCompositor/QWaylandClient>
#include <QtWaylandCompositor/QWaylandKeyboard>
#include <QtWaylandCompositor/QWaylandOutput>
#include <QtWaylandCompositor/QWaylandPointer>
#include <QtWaylandCompositor/QWaylandSeat>
#include <QtWaylandCompositor/QWaylandView>
#include <QtWaylandCompositor/QWaylandViewporter>
#include <QtWaylandCompositor/QWaylandXdgSurface>
#include <QtWaylandCompositor/QWaylandXdgOutputV1>

#include <wayland-server-core.h>
#include <qwayland-server-cursor-shape-v1.h>
#include <qwayland-server-fractional-scale-v1.h>
#include <qwayland-server-xdg-foreign-unstable-v2.h>

#include <range/v3/all.hpp>

#include <cmath>

namespace Webview {
namespace {

constexpr auto kDragIconTimeout = crl::time(100);
constexpr auto kDamageBound = 1 << 24;

struct SurfaceGeometry {
	QRect window;
	QSize surface;

	friend inline bool operator==(
		const SurfaceGeometry &,
		const SurfaceGeometry &) = default;
};

// Subsurfaces may be created before their parent gets a role
struct SurfaceState {
	std::vector<QPointer<QWaylandSurface>> stack;
	QPointer<QWaylandSurface> parent;
	QPoint position;
	rpl::lifetime lifetime;
};

using SurfaceStates = base::flat_map<
	QWaylandSurface*,
	std::unique_ptr<SurfaceState>>;

// Qt maps buffer damage ignoring wp_viewport (QTBUG-85461)
struct SurfaceDamage {
	QRegion surface;
	QRegion buffer;
};

using SurfaceDamages = base::flat_map<QWaylandSurface*, SurfaceDamage>;

struct SurfaceTexture {
	Ui::GL::Textures<1> texture;
	QSize size;
};

[[nodiscard]] const SurfaceState *FindState(
		const SurfaceStates *states,
		not_null<QWaylandSurface*> surface) {
	if (!states) {
		return nullptr;
	}
	const auto i = states->find(surface.get());
	return (i != states->end()) ? i->second.get() : nullptr;
}

void RestackState(
		not_null<SurfaceState*> state,
		not_null<QWaylandSurface*> child,
		QWaylandSurface *sibling,
		bool above) {
	auto &stack = state->stack;
	const auto data = &QPointer<QWaylandSurface>::data;
	if (sibling == child.get()
		|| !ranges::contains(stack, sibling, data)
		|| !ranges::contains(stack, child.get(), data)) {
		return;
	}
	std::erase(stack, child.get());
	const auto i = ranges::find(stack, sibling, data);
	stack.insert(above ? std::next(i) : i, child.get());
}

[[nodiscard]] QRect WindowGeometry(not_null<QWaylandXdgSurface*> xdgSurface) {
	const auto geometry = xdgSurface->windowGeometry();
	return geometry.isValid()
		? geometry
		: QRect(QPoint(), xdgSurface->surface()->destinationSize());
}

#ifndef DESKTOP_APP_DISABLE_PRIVATE_QT_API
[[nodiscard]] uint ConstraintAdjustment(not_null<QWaylandXdgPopup*> popup) {
	const auto bits = [](Qt::Orientations value, uint x, uint y) {
		return (value.testFlag(Qt::Horizontal) ? x : 0u)
			| (value.testFlag(Qt::Vertical) ? y : 0u);
	};
	return bits(popup->slideConstraints(), 1, 2)
		| bits(popup->flipConstraints(), 4, 8)
		| bits(popup->resizeConstraints(), 16, 32);
}
#endif // !DESKTOP_APP_DISABLE_PRIVATE_QT_API

[[nodiscard]] QRectF SourceRect(not_null<QWaylandSurface*> surface) {
	const auto source = surface->sourceGeometry();
	const auto scale = surface->bufferScale();
	return QRectF(source.topLeft() * scale, source.size() * scale);
}

[[nodiscard]] QRect DamageRect(const wl_argument *args) {
	const auto bound = [&](int index) {
		return std::clamp(args[index].i, -kDamageBound, kDamageBound);
	};
	return QRect(bound(0), bound(1), bound(2), bound(3));
}

[[nodiscard]] QMatrix3x3 SourceTransform(
		const QWaylandBufferRef &buffer,
		const QRectF &source) {
	const auto size = buffer.size();
	// QOpenGLTextureBlitter measures the source rectangle from the bottom.
	return QOpenGLTextureBlitter::sourceTransform(
		QRectF(
			source.x(),
			size.height() - source.y() - source.height(),
			source.width(),
			source.height()),
		size,
		((buffer.origin() == QWaylandSurface::OriginTopLeft)
			? QOpenGLTextureBlitter::OriginTopLeft
			: QOpenGLTextureBlitter::OriginBottomLeft));
}

[[nodiscard]] QImage NormalizeAlpha(QImage image) {
	if (image.format() != QImage::Format_ARGB32_Premultiplied) {
		// Converting RGBX8888 to ARGB32 keeps its undefined X byte as alpha
		const auto opaque = (image.format() == QImage::Format_RGBX8888);
		image = std::move(image).convertToFormat(opaque
			? QImage::Format_RGB32
			: QImage::Format_ARGB32_Premultiplied);
	}
	return image;
}

[[nodiscard]] QImage ImagePart(const QImage &image, QRect rect) {
	// Qt steps rows by whole pixels, only a copy aligns an odd stride
	if (image.bytesPerLine() % 4) {
		return image.copy(rect);
	}
	return QImage(
		image.constScanLine(rect.y()) + rect.x() * image.depth() / 8,
		rect.width(),
		rect.height(),
		image.bytesPerLine(),
		image.format());
}

[[nodiscard]] int PaddedLength(int length, qreal scale) {
	if (scale <= 0.) {
		return length;
	}
	const auto from = int(std::ceil(length / scale - 0.001));
	for (auto units = from; units != from + 120; ++units) {
		const auto pixels = units * scale;
		if (std::abs(pixels - std::round(pixels)) < 0.01) {
			return std::max(int(std::round(pixels)), length);
		}
	}
	return length;
}

[[nodiscard]] QImage BufferImage(
		const QWaylandBufferRef &buffer,
		QOpenGLWidget *gl,
		const QRectF &source,
		const QRect &target,
		QSize canvas) {
	if (buffer.isSharedMemory()) {
		auto result = QImage(canvas, QImage::Format_ARGB32_Premultiplied);
		result.fill(Qt::transparent);
		QPainter p(&result);
		p.setCompositionMode(QPainter::CompositionMode_Source);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		const auto image = buffer.image();
		const auto part = source.toAlignedRect() & image.rect();
		p.drawImage(
			target,
			NormalizeAlpha(ImagePart(image, part)),
			source.translated(-part.topLeft()));
		p.end();
		return result;
	} else if (!gl) {
		return QImage();
	}
	gl->makeCurrent();
	if (!gl->isValid()
		|| QOpenGLContext::currentContext() != gl->context()) {
		return QImage();
	}
	auto result = QImage();
	if (const auto texture = buffer.toOpenGLTexture()) {
		auto &f = *gl->context()->functions();
		auto fbo = QOpenGLFramebufferObject(canvas);
		fbo.bind();
		f.glViewport(0, 0, canvas.width(), canvas.height());
		f.glClearColor(0., 0., 0., 0.);
		f.glClear(GL_COLOR_BUFFER_BIT);
		f.glDisable(GL_BLEND);
		auto blitter = QOpenGLTextureBlitter();
		blitter.create();
		blitter.bind(texture->target());
		blitter.blit(
			texture->textureId(),
			QOpenGLTextureBlitter::targetTransform(
				target,
				QRect(QPoint(), canvas)),
			SourceTransform(buffer, source));
		blitter.release();
		blitter.destroy();
		fbo.release();
		result = fbo.toImage();
	}
	gl->doneCurrent();
	return result;
}

[[nodiscard]] QPixmap SurfacePixmap(
		not_null<QWaylandSurface*> surface,
		QOpenGLWidget *gl,
		qreal scale,
		qreal visible,
		qreal hostScale) {
	auto view = QWaylandView();
	view.setSurface(surface);
	view.advance();
	const auto buffer = view.currentBuffer();
	const auto size = surface->destinationSize();
	if (!buffer.hasContent() || size.isEmpty()) {
		return QPixmap();
	}
	const auto source = SourceRect(surface);
	const auto ratio = std::max(source.width() / size.width(), 1.);
	const auto content = (QSizeF(size) * ratio).toSize();
	const auto cropped = (visible < 1.);
	const auto frame = cropped
		? (QSizeF(content) * visible).toSize()
		: content;
	// Qt rounds the drag icon window size to whole logical pixels.
	const auto canvas = cropped
		? content
		: QSize(
			PaddedLength(content.width(), hostScale),
			PaddedLength(content.height(), hostScale));
	auto image = BufferImage(
		buffer,
		gl,
		source,
		QRect(QPoint(), frame),
		canvas);
	if (image.isNull()) {
		return QPixmap();
	}
	image.setDevicePixelRatio(ratio / scale);
	return QPixmap::fromImage(std::move(image));
}

[[nodiscard]] int OutputScale(qreal ratio) {
	return std::max(int(ratio), 1);
}

[[nodiscard]] qreal UnitScale(qreal ratio) {
	return OutputScale(ratio) / ratio;
}

// Qt moves what rounding drops from the scale factor into the DPI
[[nodiscard]] qreal DpiScale(qreal dpi) {
	return dpi / style::BaseDpi();
}

template <typename Value, typename Signal>
[[nodiscard]] rpl::producer<Value> ScreenValue(
		rpl::producer<not_null<QScreen*>> screen,
		Value (QScreen::*getter)() const,
		Signal signal) {
	return std::move(screen) | rpl::map([=](not_null<QScreen*> screen) {
		return rpl::single(rpl::empty) | rpl::then(
			base::qt_signal_producer(screen.get(), signal) | rpl::to_empty
		) | rpl::map([=] {
			return (screen.get()->*getter)();
		});
	}) | rpl::flatten_latest() | rpl::distinct_until_changed();
}

[[nodiscard]] rpl::producer<qreal> RatioValue(
		not_null<Ui::RpWidgetWrap*> widget) {
	return rpl::merge(
		widget->dprValue() | rpl::to_empty,
		widget->events() | rpl::filter([](not_null<QEvent*> e) {
			return (e->type() == QEvent::Show);
		}) | rpl::to_empty
	) | rpl::map([=] {
		return widget->rpWidget()->devicePixelRatio();
	});
}

void Upload(
		QOpenGLFunctions &f,
		const Ui::GL::Textures<1> &texture,
		const QImage &image,
		QRect rect,
		bool allocate) {
	const auto direct = !(image.bytesPerLine() % 4)
		&& (image.format() == QImage::Format_ARGB32_Premultiplied);
	const auto part = direct
		? QImage()
		: NormalizeAlpha(ImagePart(image, rect));
	const auto &source = direct ? image : part;
	const auto origin = direct ? rect.topLeft() : QPoint();
	texture.bind(f, 0);
	if (allocate) {
		f.glTexImage2D(
			GL_TEXTURE_2D,
			0,
			Ui::GL::kFormatRGBA,
			image.width(),
			image.height(),
			0,
			Ui::GL::kFormatRGBA,
			GL_UNSIGNED_BYTE,
			nullptr);
	}
	f.glPixelStorei(GL_UNPACK_ROW_LENGTH, source.bytesPerLine() / 4);
	f.glTexSubImage2D(
		GL_TEXTURE_2D,
		0,
		rect.x(),
		rect.y(),
		rect.width(),
		rect.height(),
		Ui::GL::kFormatRGBA,
		GL_UNSIGNED_BYTE,
		source.constScanLine(origin.y()) + origin.x() * 4);
	f.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

class SurfaceNode final {
public:
	using Repaint = Fn<void(not_null<SurfaceNode*>, const QRegion&)>;

	SurfaceNode(
		not_null<QWaylandSurface*> surface,
		QWaylandOutput *output,
		Fn<void()> update,
		Repaint repaint,
		Fn<void(not_null<QWaylandSurface*>)> added,
		Fn<void(not_null<SurfaceNode*>)> destroyed,
		const SurfaceStates *states,
		SurfaceDamages *damages,
		SurfaceNode *parent = nullptr);
	~SurfaceNode();

	[[nodiscard]] QWaylandSurface *surface() const;
	[[nodiscard]] not_null<QWaylandView*> view();
	[[nodiscard]] QRect takeDamage();

	void enumerate(
		const Fn<void(not_null<SurfaceNode*>, QPoint)> &callback,
		QPoint origin);
	void enumerateSurfaces(
		const Fn<void(not_null<QWaylandSurface*>)> &callback);

private:
	void applyDamage();
	void updateOutput();
	void addChild(not_null<QWaylandSurface*> surface);
	void removeChild(not_null<QWaylandSurface*> surface);

	const QPointer<QWaylandSurface> _surface;
	const Fn<void()> _update;
	const Repaint _repaint;
	const Fn<void(not_null<QWaylandSurface*>)> _added;
	const Fn<void(not_null<SurfaceNode*>)> _destroyed;
	const SurfaceStates *_states = nullptr;
	SurfaceDamages * const _damages = nullptr;
	SurfaceNode * const _parent = nullptr;
	const QPointer<QWaylandOutput> _output;
	QWaylandView _view;
	QRect _damage;
	QSize _size;
	QRectF _source;
	base::flat_map<QWaylandSurface*, std::unique_ptr<SurfaceNode>> _children;
	rpl::lifetime _lifetime;

};

SurfaceNode::SurfaceNode(
		not_null<QWaylandSurface*> surface,
		QWaylandOutput *output,
		Fn<void()> update,
		Repaint repaint,
		Fn<void(not_null<QWaylandSurface*>)> added,
		Fn<void(not_null<SurfaceNode*>)> destroyed,
		const SurfaceStates *states,
		SurfaceDamages *damages,
		SurfaceNode *parent)
: _surface(surface.get())
, _update(std::move(update))
, _repaint(std::move(repaint))
, _added(std::move(added))
, _destroyed(std::move(destroyed))
, _states(states)
, _damages(damages)
, _parent(parent)
, _output(output) {
	_view.setSurface(surface);
	updateOutput();
	_added(surface);

	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::hasContentChanged
	) | rpl::on_next([=] {
		updateOutput();
	}, _lifetime);

	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::redraw
	) | rpl::on_next([=] {
		applyDamage();
	}, _lifetime);

	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::childAdded
	) | rpl::on_next([=](QWaylandSurface *child) {
		addChild(child);
	}, _lifetime);

	if (const auto state = FindState(_states, surface)) {
		for (const auto &entry : state->stack) {
			if (entry && entry != surface.get()) {
				addChild(entry.data());
			}
		}
	}
}

SurfaceNode::~SurfaceNode() {
	_destroyed(this);
}

QWaylandSurface *SurfaceNode::surface() const {
	return _surface.data();
}

not_null<QWaylandView*> SurfaceNode::view() {
	return &_view;
}

QRect SurfaceNode::takeDamage() {
	return base::take(_damage);
}

void SurfaceNode::applyDamage() {
	const auto surface = _surface.data();
	const auto damage = _damages->take(surface).value_or(SurfaceDamage());
	const auto size = surface->destinationSize();
	const auto source = SourceRect(surface);
	const auto bounds = QRect(QPoint(), size);
	const auto buffer = QRect(QPoint(), surface->bufferSize());
	auto dirty = QRegion();
	if (!bounds.isEmpty() && !source.isEmpty()) {
		const auto ratioX = source.width() / size.width();
		const auto ratioY = source.height() / size.height();
		for (const auto &rect : damage.surface & bounds) {
			dirty += rect;
			_damage |= QRectF(
				source.x() + rect.x() * ratioX,
				source.y() + rect.y() * ratioY,
				rect.width() * ratioX,
				rect.height() * ratioY
			).toAlignedRect() & buffer;
		}
		for (const auto &rect : damage.buffer & buffer) {
			_damage |= rect;
			dirty += QRectF(
				(rect.x() - source.x()) / ratioX,
				(rect.y() - source.y()) / ratioY,
				rect.width() / ratioX,
				rect.height() / ratioY
			).toAlignedRect() & bounds;
		}
	}
	if (_size != size || _source != source) {
		_size = size;
		_source = source;
		_update();
	} else {
		_repaint(this, dirty);
	}
}

void SurfaceNode::enumerate(
		const Fn<void(not_null<SurfaceNode*>, QPoint)> &callback,
		QPoint origin) {
	const auto surface = _surface.data();
	const auto state = surface ? FindState(_states, surface) : nullptr;
	if (!state) {
		if (surface) {
			callback(this, origin);
		}
		return;
	}
	const auto mapped = surface->hasContent();
	for (const auto &entry : state->stack) {
		const auto known = entry.data();
		if (known == surface) {
			callback(this, origin);
		} else if (mapped && known) {
			const auto i = _children.find(known);
			const auto childState = FindState(_states, known);
			if (i != end(_children) && childState) {
				i->second->enumerate(callback, origin + childState->position);
			}
		}
	}
}

void SurfaceNode::enumerateSurfaces(
		const Fn<void(not_null<QWaylandSurface*>)> &callback) {
	if (_surface) {
		callback(_surface.data());
	}
	for (const auto &[known, child] : _children) {
		child->enumerateSurfaces(callback);
	}
}

void SurfaceNode::updateOutput() {
	const auto shown = _surface
		&& _surface->hasContent()
		&& (!_parent || _parent->_view.output());
	const auto output = shown ? _output.data() : nullptr;
	if (_view.output() == output) {
		return;
	}
	_view.setOutput(output);
	for (const auto &[known, child] : _children) {
		child->updateOutput();
	}
}

void SurfaceNode::addChild(not_null<QWaylandSurface*> surface) {
	if (_children.contains(surface.get())) {
		return;
	}

	auto owned = std::make_unique<SurfaceNode>(
		surface,
		_output.data(),
		_update,
		_repaint,
		_added,
		_destroyed,
		_states,
		_damages,
		this);
	const auto child = owned.get();
	_children.emplace(surface.get(), std::move(owned));

	rpl::merge(
		base::qt_signal_producer(
			surface.get(),
			&QWaylandSurface::subsurfacePositionChanged
		) | rpl::to_empty,
		base::qt_signal_producer(
			surface.get(),
			&QWaylandSurface::subsurfacePlaceAbove
		) | rpl::to_empty,
		base::qt_signal_producer(
			surface.get(),
			&QWaylandSurface::subsurfacePlaceBelow
		) | rpl::to_empty,
		base::qt_signal_producer(
			surface.get(),
			&QWaylandSurface::parentChanged
		) | rpl::to_empty
	) | rpl::on_next(_update, child->_lifetime);

	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::parentChanged
	) | rpl::on_next([=](QWaylandSurface *parent, QWaylandSurface *) {
		if (parent != _surface) {
			removeChild(surface);
		}
	}, child->_lifetime);

	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::surfaceDestroyed
	) | rpl::on_next([=] {
		removeChild(surface);
	}, child->_lifetime);

	_update();
}

void SurfaceNode::removeChild(not_null<QWaylandSurface*> surface) {
	_children.remove(surface.get());
	_update();
}

[[nodiscard]] std::optional<Qt::CursorShape> CursorShape(
		uint32_t shape,
		int version) {
	using Device = QtWaylandServer::wp_cursor_shape_device_v1;
	switch (shape) {
	case Device::shape_default: return Qt::ArrowCursor;
	case Device::shape_context_menu: return Qt::ArrowCursor;
	case Device::shape_help: return Qt::WhatsThisCursor;
	case Device::shape_pointer: return Qt::PointingHandCursor;
	case Device::shape_progress: return Qt::BusyCursor;
	case Device::shape_wait: return Qt::WaitCursor;
	case Device::shape_cell: return Qt::CrossCursor;
	case Device::shape_crosshair: return Qt::CrossCursor;
	case Device::shape_text: return Qt::IBeamCursor;
	case Device::shape_vertical_text: return Qt::IBeamCursor;
	case Device::shape_alias: return Qt::DragLinkCursor;
	case Device::shape_copy: return Qt::DragCopyCursor;
	case Device::shape_move: return Qt::DragMoveCursor;
	case Device::shape_no_drop: return Qt::ForbiddenCursor;
	case Device::shape_not_allowed: return Qt::ForbiddenCursor;
	case Device::shape_grab: return Qt::OpenHandCursor;
	case Device::shape_grabbing: return Qt::ClosedHandCursor;
	case Device::shape_e_resize: return Qt::SizeHorCursor;
	case Device::shape_n_resize: return Qt::UpArrowCursor;
	case Device::shape_ne_resize: return Qt::SizeBDiagCursor;
	case Device::shape_nw_resize: return Qt::SizeFDiagCursor;
	case Device::shape_s_resize: return Qt::SizeVerCursor;
	case Device::shape_se_resize: return Qt::SizeFDiagCursor;
	case Device::shape_sw_resize: return Qt::SizeBDiagCursor;
	case Device::shape_w_resize: return Qt::SizeHorCursor;
	case Device::shape_ew_resize: return Qt::SizeHorCursor;
	case Device::shape_ns_resize: return Qt::SizeVerCursor;
	case Device::shape_nesw_resize: return Qt::SizeBDiagCursor;
	case Device::shape_nwse_resize: return Qt::SizeFDiagCursor;
	case Device::shape_col_resize: return Qt::SplitHCursor;
	case Device::shape_row_resize: return Qt::SplitVCursor;
	case Device::shape_all_scroll: return Qt::SizeAllCursor;
	case Device::shape_zoom_in: return Qt::ArrowCursor;
	case Device::shape_zoom_out: return Qt::ArrowCursor;
	case Device::shape_dnd_ask:
		return (version >= 2)
			? std::make_optional(Qt::DragCopyCursor)
			: std::nullopt;
	case Device::shape_all_resize:
		return (version >= 2)
			? std::make_optional(Qt::SizeAllCursor)
			: std::nullopt;
	}
	return std::nullopt;
}

class CursorShapeDevice final
	: public QtWaylandServer::wp_cursor_shape_device_v1 {
public:
	explicit CursorShapeDevice(Fn<void(wl_client*, Qt::CursorShape)> apply);

protected:
	void wp_cursor_shape_device_v1_destroy(Resource *resource) override;
	void wp_cursor_shape_device_v1_set_shape(
		Resource *resource,
		uint32_t serial,
		uint32_t shape) override;

private:
	const Fn<void(wl_client*, Qt::CursorShape)> _apply;

};

class CursorShapeManager final
	: public QtWaylandServer::wp_cursor_shape_manager_v1 {
public:
	CursorShapeManager(
		wl_display *display,
		Fn<void(wl_client*, Qt::CursorShape)> apply);

protected:
	void wp_cursor_shape_manager_v1_destroy(Resource *resource) override;
	void wp_cursor_shape_manager_v1_get_pointer(
		Resource *resource,
		uint32_t id,
		wl_resource *pointer) override;
	void wp_cursor_shape_manager_v1_get_tablet_tool_v2(
		Resource *resource,
		uint32_t id,
		wl_resource *tool) override;

private:
	CursorShapeDevice _pointers;
	CursorShapeDevice _tools;

};

CursorShapeDevice::CursorShapeDevice(
		Fn<void(wl_client*, Qt::CursorShape)> apply)
: _apply(std::move(apply)) {
}

void CursorShapeDevice::wp_cursor_shape_device_v1_destroy(
		Resource *resource) {
	wl_resource_destroy(resource->handle);
}

void CursorShapeDevice::wp_cursor_shape_device_v1_set_shape(
		Resource *resource,
		uint32_t,
		uint32_t shape) {
	const auto cursor = CursorShape(shape, resource->version());
	if (!cursor) {
		wl_resource_post_error(
			resource->handle,
			error_invalid_shape,
			"invalid shape %u",
			shape);
		return;
	}
	_apply(resource->client(), *cursor);
}

CursorShapeManager::CursorShapeManager(
		wl_display *display,
		Fn<void(wl_client*, Qt::CursorShape)> apply)
: wp_cursor_shape_manager_v1(display, interfaceVersion())
, _pointers(std::move(apply))
, _tools([](wl_client*, Qt::CursorShape) {}) {
}

void CursorShapeManager::wp_cursor_shape_manager_v1_destroy(
		Resource *resource) {
	wl_resource_destroy(resource->handle);
}

void CursorShapeManager::wp_cursor_shape_manager_v1_get_pointer(
		Resource *resource,
		uint32_t id,
		wl_resource *) {
	_pointers.add(resource->client(), id, resource->version());
}

void CursorShapeManager::wp_cursor_shape_manager_v1_get_tablet_tool_v2(
		Resource *resource,
		uint32_t id,
		wl_resource *) {
	// Tablets aren't supported, so their shapes never apply
	_tools.add(resource->client(), id, resource->version());
}

class FractionalScales final
	: public QtWaylandServer::wp_fractional_scale_v1 {
public:
	FractionalScales(
		Fn<void(wl_resource*)> released,
		Fn<void(wl_resource*)> destroyed);

protected:
	void wp_fractional_scale_v1_destroy(Resource *resource) override;
	void wp_fractional_scale_v1_destroy_resource(Resource *resource) override;

private:
	const Fn<void(wl_resource*)> _released;
	const Fn<void(wl_resource*)> _destroyed;

};

class FractionalManager final
	: public QtWaylandServer::wp_fractional_scale_manager_v1 {
public:
	FractionalManager(wl_display *display, Fn<qreal()> fallback);

	[[nodiscard]] bool tracks(not_null<QWaylandSurface*> surface) const;
	[[nodiscard]] auto trackedChanges() const
		-> rpl::producer<not_null<QWaylandSurface*>>;
	void setScale(not_null<QWaylandSurface*> surface, qreal scale);

protected:
	void wp_fractional_scale_manager_v1_destroy(Resource *resource) override;
	void wp_fractional_scale_manager_v1_get_fractional_scale(
		Resource *resource,
		uint32_t id,
		wl_resource *surface) override;

private:
	struct Entry {
		wl_resource *resource = nullptr;
		uint32_t wanted = 0;
		uint32_t sent = 0;
	};

	[[nodiscard]] Entry &entryFor(not_null<QWaylandSurface*> surface);
	QWaylandSurface *detach(wl_resource *resource);
	void send(Entry &entry);

	const Fn<qreal()> _fallback;
	FractionalScales _objects;
	base::flat_map<QWaylandSurface*, Entry> _entries;
	rpl::event_stream<not_null<QWaylandSurface*>> _trackedChanges;
	QObject _guard;

};

FractionalScales::FractionalScales(
		Fn<void(wl_resource*)> released,
		Fn<void(wl_resource*)> destroyed)
: _released(std::move(released))
, _destroyed(std::move(destroyed)) {
}

void FractionalScales::wp_fractional_scale_v1_destroy(Resource *resource) {
	_released(resource->handle);
	wl_resource_destroy(resource->handle);
}

void FractionalScales::wp_fractional_scale_v1_destroy_resource(
		Resource *resource) {
	_destroyed(resource->handle);
}

FractionalManager::FractionalManager(
		wl_display *display,
		Fn<qreal()> fallback)
: wp_fractional_scale_manager_v1(display, interfaceVersion())
, _fallback(std::move(fallback))
, _objects([=](wl_resource *resource) {
	if (const auto surface = detach(resource)) {
		_trackedChanges.fire(surface);
	}
}, [=](wl_resource *resource) {
	// Also called in client teardown, too late to relayout
	detach(resource);
}) {
}

bool FractionalManager::tracks(
		not_null<QWaylandSurface*> surface) const {
	const auto i = _entries.find(surface.get());
	return (i != _entries.end()) && i->second.resource;
}

auto FractionalManager::trackedChanges() const
-> rpl::producer<not_null<QWaylandSurface*>> {
	return _trackedChanges.events();
}

void FractionalManager::setScale(
		not_null<QWaylandSurface*> surface,
		qreal scale) {
	auto &entry = entryFor(surface);
	// The scale is sent as the numerator over 120
	entry.wanted = uint32_t(std::lround(scale * 120));
	send(entry);
}

auto FractionalManager::entryFor(not_null<QWaylandSurface*> surface)
-> Entry& {
	const auto i = _entries.find(surface.get());
	if (i != _entries.end()) {
		return i->second;
	}
	QObject::connect(
		surface.get(),
		&QWaylandSurface::surfaceDestroyed,
		&_guard,
		[=] { _entries.remove(surface.get()); });
	return _entries[surface.get()];
}

QWaylandSurface *FractionalManager::detach(wl_resource *resource) {
	for (auto &[surface, entry] : _entries) {
		if (entry.resource == resource) {
			entry.resource = nullptr;
			entry.sent = 0;
			return surface;
		}
	}
	return nullptr;
}

void FractionalManager::send(Entry &entry) {
	if (entry.resource && entry.wanted && entry.sent != entry.wanted) {
		entry.sent = entry.wanted;
		_objects.send_preferred_scale(entry.resource, entry.sent);
	}
}

void FractionalManager::wp_fractional_scale_manager_v1_destroy(
		Resource *resource) {
	wl_resource_destroy(resource->handle);
}

void FractionalManager::wp_fractional_scale_manager_v1_get_fractional_scale(
		Resource *resource,
		uint32_t id,
		wl_resource *wlSurface) {
	const auto surface = QWaylandSurface::fromResource(wlSurface);
	if (!surface) {
		return;
	}
	auto &entry = entryFor(surface);
	if (entry.resource) {
		wl_resource_post_error(
			resource->handle,
			error_fractional_scale_exists,
			"the surface already has a fractional scale object");
		return;
	}
	if (!entry.wanted) {
		entry.wanted = uint32_t(std::lround(_fallback() * 120));
	}
	entry.resource = _objects.add(
		resource->client(),
		id,
		resource->version())->handle;
	send(entry);
	_trackedChanges.fire(surface);
}

class ForeignExported final : public QtWaylandServer::zxdg_exported_v2 {
public:
	explicit ForeignExported(Fn<void(wl_resource*)> destroyed);

protected:
	void zxdg_exported_v2_destroy(Resource *resource) override;
	void zxdg_exported_v2_destroy_resource(Resource *resource) override;

private:
	const Fn<void(wl_resource*)> _destroyed;

};

class ForeignExporter final : public QtWaylandServer::zxdg_exporter_v2 {
public:
	ForeignExporter(
		wl_display *display,
		Fn<QWidget*(QWaylandSurface*)> widget);

protected:
	void zxdg_exporter_v2_destroy(Resource *resource) override;
	void zxdg_exporter_v2_export_toplevel(
		Resource *resource,
		uint32_t id,
		wl_resource *surface) override;

private:
	void sendHandle(
		wl_resource *exported,
		uint64 serial,
		const std::string &id);

	const Fn<QWidget*(QWaylandSurface*)> _widget;
	ForeignExported _exported;
	base::flat_map<wl_resource*, uint64> _pending;
	uint64 _serial = 0;
	QObject _guard;

};

ForeignExported::ForeignExported(Fn<void(wl_resource*)> destroyed)
: _destroyed(std::move(destroyed)) {
}

void ForeignExported::zxdg_exported_v2_destroy(Resource *resource) {
	wl_resource_destroy(resource->handle);
}

void ForeignExported::zxdg_exported_v2_destroy_resource(Resource *resource) {
	_destroyed(resource->handle);
}

ForeignExporter::ForeignExporter(
		wl_display *display,
		Fn<QWidget*(QWaylandSurface*)> widget)
: zxdg_exporter_v2(display, interfaceVersion())
, _widget(std::move(widget))
, _exported([=](wl_resource *exported) {
	_pending.remove(exported);
}) {
}

void ForeignExporter::zxdg_exporter_v2_destroy(Resource *resource) {
	wl_resource_destroy(resource->handle);
}

void ForeignExporter::zxdg_exporter_v2_export_toplevel(
		Resource *resource,
		uint32_t id,
		wl_resource *wlSurface) {
	const auto surface = QWaylandSurface::fromResource(wlSurface);
	if (!surface || surface->role() != QWaylandXdgToplevel::role()) {
		wl_resource_post_error(
			resource->handle,
			error_invalid_surface,
			"the surface is not an xdg_toplevel");
		return;
	}
	const auto widget = _widget(surface);
	const auto exported = _exported.add(
		resource->client(),
		id,
		resource->version())->handle;
	const auto serial = _pending[exported] = ++_serial;
	base::Platform::XDP::ParentWindowID(
		widget ? widget->window()->windowHandle() : nullptr,
		crl::guard(&_guard, [=](std::string id) {
			sendHandle(exported, serial, id);
		}));
}

void ForeignExporter::sendHandle(
		wl_resource *exported,
		uint64 serial,
		const std::string &id) {
	const auto i = _pending.find(exported);
	if (i == _pending.end() || i->second != serial) {
		return;
	}
	_pending.erase(i);
	// Portals resolve the handle with the host compositor
	constexpr auto prefix = std::string_view("wayland:");
	_exported.send_handle(
		exported,
		(id.starts_with(prefix)
			? QString::fromStdString(id.substr(prefix.size()))
			: QString()));
}

} // namespace

class Compositor::Output final : public QWaylandOutput {
public:
	Output(
		not_null<Compositor*> compositor,
		not_null<Ui::RpWidgetWrap*> widget,
		rpl::producer<bool> fractional);

private:
	QWaylandXdgOutputV1 _xdg;
	rpl::lifetime _lifetime;

};

class Compositor::Display final
	: public Ui::GL::Renderer
	, public base::has_weak_ptr {
public:
	Display(not_null<Compositor*> compositor, Output *output);

	void attach(not_null<Ui::RpWidgetWrap*> widget);

	[[nodiscard]] not_null<Ui::RpWidgetWrap*> widget() const;
	[[nodiscard]] Output *output() const;
	[[nodiscard]] bool hasSurface() const;
	[[nodiscard]] bool hasView(QWaylandView *view) const;
	[[nodiscard]] qreal scale() const;
	[[nodiscard]] rpl::producer<qreal> scaleValue() const;

	void setSurface(QWaylandSurface *surface);
	void setOrigin(QPoint origin);
	void setBackground(QColor color);
	void setParentDisplay(not_null<Display*> parent);
	void setHeld(bool held);
	void releaseGrab(not_null<QWaylandSeat*> seat);
	void releaseButtons(not_null<QWaylandSeat*> seat);
	void dropGrab();
	void cancelTouch(not_null<QWaylandSeat*> seat);
	[[nodiscard]] bool touching() const;
	[[nodiscard]] bool holdsPointerGrab(QWaylandSurface *surface) const;
	[[nodiscard]] bool holdsTouchGrab(QWaylandSurface *surface) const;
	void sendPreferredScale(not_null<QWaylandSurface*> surface);
	void requestFrameCallbacks();

	void init(QOpenGLFunctions &f) override;
	void deinit(QOpenGLFunctions *f) override;
	void paint(not_null<QOpenGLWidget*> widget, QOpenGLFunctions &f) override;
	[[nodiscard]] std::optional<QColor> clearColor() override;
	void paintFallback(
		QPainter &p,
		const QRegion &clip,
		Ui::GL::Backend backend) override;

private:
	struct Target {
		not_null<SurfaceNode*> node;
		QPoint position;
	};

	[[nodiscard]] std::vector<Target> targets() const;
	[[nodiscard]] QRectF opaqueRect() const;
	[[nodiscard]] std::optional<Target> targetAt(QPointF position) const;
	[[nodiscard]] std::optional<Target> targetFor(QWaylandView *view) const;
	[[nodiscard]] QWaylandView *viewAt(QPointF position) const;
	[[nodiscard]] Display *pointerTarget(QPointF global);
	void update();
	void update(not_null<SurfaceNode*> node, const QRegion &region);
	void destroyTexture(not_null<SurfaceNode*> node);
	void updateFractional();
	void updateScale(qreal scale);
	void sendFrameCallbacks();
	void syncPointer();
	void trackWindow();
	void leaveDrag();
	void sendMouseMove(not_null<QWaylandSeat*> seat, QPointF global);
	void sendLocalMouseMove(not_null<QWaylandSeat*> seat, QPointF position);
	[[nodiscard]] DataDeviceManager *dataDevices() const;
	void sendDragMove(
		not_null<DataDeviceManager*> drag,
		not_null<QDropEvent*> e);
	[[nodiscard]] base::EventFilterResult filterEvent(not_null<QEvent*> e);

	const QPointer<Compositor> _compositor;
	base::unique_qptr<Output> _ownedOutput;
	QPointer<Output> _output;
	Ui::RpWidgetWrap *_widget = nullptr;
	base::flat_map<SurfaceNode*, SurfaceTexture> _textures;
	std::unique_ptr<SurfaceNode> _root;
	QPoint _origin;
	QColor _background = Qt::transparent;
	bool _held = false;
	rpl::variable<qreal> _scale = 1.;
	rpl::variable<bool> _fractional = false;
	rpl::lifetime _fractionalLifetime;
	rpl::lifetime _scaleLifetime;
	std::optional<QOpenGLTextureBlitter> _blitter;
	QPointer<QWaylandView> _grab;
	base::flat_map<int, QPointer<QWaylandView>> _touches;
	QPointer<QWaylandClient> _touchClient;
	base::weak_ptr<Display> _parentDisplay;
	base::unique_qptr<QObject> _filter;
	base::unique_qptr<QObject> _windowFilter;
	Ui::FrameRequester _frames;

};

class Compositor::Chrome final {
public:
	Chrome(
		not_null<QWaylandXdgSurface*> xdgSurface,
		not_null<Display*> display,
		base::unique_qptr<QWidget> window);
	~Chrome();

	[[nodiscard]] Display *display() const;
	[[nodiscard]] bool dismissed() const;
	[[nodiscard]] QPoint geometryPosition() const;
	[[nodiscard]] rpl::producer<> surfaceCompleted() const;
	[[nodiscard]] rpl::lifetime &lifetime();

private:
	void trackGeometry(
		not_null<QWaylandXdgSurface*> xdgSurface,
		not_null<Display*> display);
	void trackUnmap(not_null<QWaylandXdgSurface*> xdgSurface);
	void updatePopupWindow(const SurfaceGeometry &geometry, qreal scale);
	void trackToplevel(
		not_null<QWaylandXdgToplevel*> toplevel,
		not_null<Display*> display);
	void sendConfigure(not_null<QWaylandXdgToplevel*> toplevel);
	void trackSizeLimits(
		not_null<QWaylandXdgToplevel*> toplevel,
		not_null<Display*> display);
	void setHeld(bool held);
	void followClient();
	void setupWindow(not_null<QWaylandXdgSurface*> xdgSurface);

	const not_null<QWaylandXdgSurface*> _xdgSurface;
	const base::weak_ptr<Display> _display;
	const base::unique_qptr<QWidget> _window;
	rpl::variable<bool> _completed = false;
	bool _held = false;
	bool _following = false;
	bool _dismissed = false;
	bool _unmapped = false;
	rpl::lifetime _lifetime;

};

struct Compositor::Private {
	Private(not_null<Compositor*> compositor, bool gpu)
	: compositor(compositor)
	, shell(compositor)
	, xdgOutput(compositor)
	, viewporter(compositor)
	, logger(wl_display_add_protocol_logger(compositor->display(), Log, this))
	, gpu(gpu) {
	}
	~Private() {
		if (logger) {
			wl_protocol_logger_destroy(logger);
		}
	}

	static void Log(
		void *data,
		wl_protocol_logger_type direction,
		const wl_protocol_logger_message *message);
	void request(not_null<const wl_protocol_logger_message*> message);

	[[nodiscard]] not_null<Display*> createDisplay(
		QWidget *parent,
		Output *output);
	not_null<Chrome*> addChrome(
		not_null<QWaylandXdgSurface*> xdgSurface,
		not_null<Display*> display,
		base::unique_qptr<QWidget> window);
	void toplevelCreated(not_null<QWaylandXdgSurface*> xdgSurface);
	void trackParent(
		not_null<QWaylandXdgToplevel*> toplevel,
		not_null<QWidget*> window,
		rpl::lifetime &lifetime);
	void popupCreated(
		not_null<QWaylandXdgPopup*> popup,
		not_null<QWaylandXdgSurface*> xdgSurface);
	void showPopup(
		not_null<QWaylandXdgPopup*> popup,
		not_null<Chrome*> chrome);
	void sendPopupPlacement(
		not_null<QWaylandXdgPopup*> popup,
		not_null<Chrome*> chrome,
		not_null<QRect*> sent);
	void trackSurface(not_null<QWaylandSurface*> surface);
	[[nodiscard]] Display *displayFor(QWaylandView *view) const;
	[[nodiscard]] QWidget *widgetFor(QWaylandSurface *surface) const;
	[[nodiscard]] Display *cursorTarget(
		not_null<QWaylandSeat*> seat,
		QWaylandClient *client);
	void setupCursor(not_null<QWaylandSeat*> seat);
	void setCursor(
		not_null<QWaylandSeat*> seat,
		QWaylandSurface *surface,
		QPoint hotspot,
		QWaylandClient *client);
	void setCursorShape(
		not_null<QWaylandSeat*> seat,
		Qt::CursorShape shape,
		QWaylandClient *client);
	void updateCursor();
	void resetCursor();
	void startHostDrag();
	void trackDragIcon();

	const not_null<Compositor*> compositor;
	QWaylandXdgShell shell;
	QWaylandXdgOutputManagerV1 xdgOutput;
	QWaylandViewporter viewporter;
	wl_protocol_logger *logger = nullptr;
	const bool gpu = false;
	QColor background;
	base::weak_ptr<Display> display;
	base::flat_set<quint32> pressedKeys;
	Qt::MouseButtons pressedButtons;
	SurfaceStates states;
	SurfaceDamages damages;
	base::flat_map<QWaylandXdgSurface*, std::unique_ptr<Chrome>> chromes;
	base::flat_map<
		std::pair<wl_client*, uint32_t>,
		QPointer<QWaylandXdgSurface>> popupSurfaces;
	QWaylandView cursorView;
	QPoint cursorHotspot;
	base::weak_ptr<Display> cursorDisplay;
	rpl::lifetime cursorLifetime;
	base::weak_ptr<Display> grabDisplay;
	base::weak_ptr<Display> pointerDisplay;
	std::optional<QPointF> pointerGlobal;
	base::weak_ptr<Display> touchDisplay;
	base::weak_ptr<Display> dragDisplay;
	bool dragByTouch = false;
	bool hostDragRunning = false;
	bool dragIconWaited = false;
	rpl::lifetime dragIconLifetime;
	QWaylandView dragIconView;
	rpl::lifetime dragIconViewLifetime;
	std::unique_ptr<CursorShapeManager> cursorShapes;
	std::unique_ptr<FractionalManager> fractionalScales;
	std::unique_ptr<ForeignExporter> foreignExporter;
	std::unique_ptr<DataDeviceManager> dataDevices;
	rpl::lifetime lifetime;
};

Compositor::Output::Output(
		not_null<Compositor*> compositor,
		not_null<Ui::RpWidgetWrap*> widget,
		rpl::producer<bool> fractional)
: QWaylandOutput(compositor, nullptr)
, _xdg(this, &compositor->_private->xdgOutput) {
	rpl::combine(
		ScreenValue(
			widget->screenValue(),
			&QScreen::size,
			&QScreen::geometryChanged),
		ScreenValue(
			widget->screenValue(),
			&QScreen::refreshRate,
			&QScreen::refreshRateChanged),
		RatioValue(widget),
		widget->dpiValue(),
		std::move(fractional)
	) | rpl::on_next([=](
			QSize screenSize,
			qreal refreshRate,
			qreal ratio,
			qreal dpi,
			bool fractional) {
		const auto unit = fractional ? DpiScale(dpi) : UnitScale(ratio);
		// Only a hint for fractional clients, others round it up too
		const auto scale = fractional
			? int(std::ceil(ratio * unit))
			: OutputScale(ratio);
		const auto size = QSizeF(screenSize);
		_xdg.setLogicalSize((size / unit).toSize());
		const QWaylandOutputMode mode(
			(size * ratio).toSize(),
			int(std::floor(refreshRate * 1000)));
		if (mode == currentMode() && scale == scaleFactor()) {
			return;
		}
		addMode(mode, true);
		setCurrentMode(mode);
		setScaleFactor(scale);
	}, _lifetime);
}

Compositor::Display::Display(not_null<Compositor*> compositor, Output *output)
: _compositor(compositor.get())
, _output(output)
, _frames([=] { sendFrameCallbacks(); }) {
}

void Compositor::Display::attach(not_null<Ui::RpWidgetWrap*> widget) {
	_widget = widget;
	const auto raw = widget->rpWidget();
	raw->setMouseTracking(true);
	raw->setFocusPolicy(Qt::StrongFocus);
	raw->setAttribute(Qt::WA_AcceptTouchEvents);
	raw->setAcceptDrops(true);
	if (!_output) {
		_ownedOutput = base::make_unique_q<Output>(
			_compositor,
			widget,
			_fractional.value());
		_output = _ownedOutput.get();
	}
	_scaleLifetime.destroy();
	rpl::combine(
		RatioValue(widget),
		widget->dpiValue(),
		_fractional.value()
	) | rpl::on_next([=](qreal ratio, qreal dpi, bool fractional) {
		updateScale(fractional ? DpiScale(dpi) : UnitScale(ratio));
	}, _scaleLifetime);
	const auto filter = [=](not_null<QEvent*> e) {
		return filterEvent(e);
	};
	_filter.reset(base::install_event_filter(raw, filter));
}

not_null<Ui::RpWidgetWrap*> Compositor::Display::widget() const {
	return _widget;
}

Compositor::Output *Compositor::Display::output() const {
	return _output;
}

bool Compositor::Display::hasSurface() const {
	return _root != nullptr;
}

bool Compositor::Display::hasView(QWaylandView *view) const {
	return targetFor(view).has_value();
}

qreal Compositor::Display::scale() const {
	return _scale.current();
}

rpl::producer<qreal> Compositor::Display::scaleValue() const {
	return _scale.value();
}

void Compositor::Display::setSurface(QWaylandSurface *surface) {
	const auto seat = _compositor ? _compositor->defaultSeat() : nullptr;
	if (seat && _root && seat->keyboardFocus() == _root->surface()) {
		seat->setKeyboardFocus(nullptr);
	}
	leaveDrag();
	_grab = nullptr;
	_touches.clear();
	_root = nullptr;
	_fractionalLifetime.destroy();
	if (!surface) {
		update();
		return;
	}
	if (seat && _widget->rpWidget()->hasFocus()) {
		seat->setKeyboardFocus(surface);
	}
	_root = std::make_unique<SurfaceNode>(
		surface,
		_output,
		[=] { update(); },
		[=](not_null<SurfaceNode*> node, const QRegion &region) {
			update(node, region);
		},
		[=](not_null<QWaylandSurface*> added) { sendPreferredScale(added); },
		[=](not_null<SurfaceNode*> node) { destroyTexture(node); },
		&_compositor->_private->states,
		&_compositor->_private->damages);
	if (const auto scales = _compositor->_private->fractionalScales.get()) {
		scales->trackedChanges(
		) | rpl::filter([=](not_null<QWaylandSurface*> changed) {
			return (changed.get() == surface);
		}) | rpl::on_next([=] {
			updateFractional();
		}, _fractionalLifetime);
	}
	updateFractional();
}

void Compositor::Display::setOrigin(QPoint origin) {
	_origin = origin;
	update();
}

void Compositor::Display::setBackground(QColor color) {
	_background = color;
	update();
}

void Compositor::Display::setParentDisplay(not_null<Display*> parent) {
	_parentDisplay = base::make_weak(parent);
}

void Compositor::Display::setHeld(bool held) {
	if (_held == held) {
		return;
	}
	_held = held;
	_widget->rpWidget()->setUpdatesEnabled(!held);
	if (held) {
		sendFrameCallbacks();
	}
}

void Compositor::Display::init(QOpenGLFunctions &f) {
	_blitter.emplace();
	_blitter->create();

	const auto context = QOpenGLContext::currentContext();
	const auto widget = static_cast<QOpenGLWidget*>(_widget->rpWidget());
	// Let QtWaylandCompositor free its textures with the context current
	QObject::connect(
		context,
		&QOpenGLContext::aboutToBeDestroyed,
		context,
		[=] { widget->makeCurrent(); });
}

void Compositor::Display::deinit(QOpenGLFunctions *f) {
	for (auto &[node, entry] : _textures) {
		entry.texture.destroy(f);
	}
	_textures.clear();
	if (_blitter && f) {
		_blitter->destroy();
	}
	_blitter.reset();
}

void Compositor::Display::paint(
		not_null<QOpenGLWidget*> widget,
		QOpenGLFunctions &f) {
	if (!_blitter) {
		return;
	}
	const auto list = targets();
	const auto factor = widget->devicePixelRatio() * scale();
	const auto viewport = QRect(
		QPoint(),
		widget->size() * widget->devicePixelRatio());
	f.glEnable(GL_BLEND);
	f.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	auto bound = GLenum();
	for (const auto &[node, position] : list) {
		node->view()->advance();
		const auto buffer = node->view()->currentBuffer();
		if (!buffer.hasContent()) {
			continue;
		}
		auto id = GLuint();
		auto target = GLenum(GL_TEXTURE_2D);
		auto swizzle = false;
		if (buffer.isSharedMemory()) {
			const auto image = buffer.image();
			if (image.isNull()) {
				continue;
			}
			auto &entry = _textures[node.get()];
			const auto damage = node->takeDamage() & image.rect();
			const auto allocate = !entry.texture.created()
				|| (entry.size != image.size());
			entry.texture.ensureCreated(f);
			if (allocate) {
				entry.size = image.size();
				Upload(f, entry.texture, image, image.rect(), true);
			} else if (!damage.isEmpty()) {
				Upload(f, entry.texture, image, damage, false);
			}
			id = entry.texture.id(0);
			swizzle = Ui::GL::kSwizzleRedBlue;
		} else if (const auto texture = buffer.toOpenGLTexture()) {
			id = texture->textureId();
			target = GLenum(texture->target());
		} else {
			continue;
		}
		if (target != bound) {
			if (bound) {
				_blitter->release();
			}
			bound = target;
			_blitter->bind(bound);
		}
		const auto rect = QRectF(
			QPointF(position) * factor,
			QSizeF(node->surface()->destinationSize()) * factor);
		const auto transform = QOpenGLTextureBlitter::targetTransform(
			rect,
			viewport);
		const auto source = SourceTransform(
			buffer,
			SourceRect(node->surface()));
		if (node->surface()->isOpaque()) {
			f.glDisable(GL_BLEND);
		} else {
			f.glEnable(GL_BLEND);
		}
		_blitter->setRedBlueSwizzle(swizzle);
		_blitter->blit(id, transform, source);
	}
	if (bound) {
		_blitter->release();
	}
	requestFrameCallbacks();
	syncPointer();
}

std::optional<QColor> Compositor::Display::clearColor() {
	const auto widget = _widget->rpWidget();
	const auto ratio = widget->devicePixelRatio();
	const auto opaque = opaqueRect();
	const auto covered = QRectF(
		opaque.topLeft() * ratio,
		opaque.size() * ratio
	).toRect();
	if (covered.contains(QRect(QPoint(), widget->size() * ratio))) {
		return std::nullopt;
	}
	return _background;
}

void Compositor::Display::paintFallback(
		QPainter &p,
		const QRegion &clip,
		Ui::GL::Backend backend) {
	const auto opaque = opaqueRect();
	const auto left = int(std::ceil(opaque.left()));
	const auto top = int(std::ceil(opaque.top()));
	const auto right = int(std::floor(opaque.right()));
	const auto bottom = int(std::floor(opaque.bottom()));
	const auto covered = QRect(left, top, right - left, bottom - top);
	p.setCompositionMode(QPainter::CompositionMode_Source);
	for (const auto &rect : clip - covered) {
		p.fillRect(rect, _background);
	}
	const auto list = targets();
	const auto factor = scale();
	for (const auto &[node, position] : list) {
		node->view()->advance();
		const auto buffer = node->view()->currentBuffer();
		if (!buffer.hasContent() || !buffer.isSharedMemory()) {
			continue;
		}
		const auto rect = QRectF(
			QPointF(position) * factor,
			QSizeF(node->surface()->destinationSize()) * factor);
		const auto visible = QRectF(clip.boundingRect()) & rect;
		if (visible.isEmpty()) {
			continue;
		}
		const auto image = buffer.image();
		const auto source = SourceRect(node->surface());
		const auto ratioX = source.width() / rect.width();
		const auto ratioY = source.height() / rect.height();
		const auto part = QRectF(
			source.x() + (visible.x() - rect.x()) * ratioX,
			source.y() + (visible.y() - rect.y()) * ratioY,
			visible.width() * ratioX,
			visible.height() * ratioY
		).toAlignedRect() & image.rect();
		if (part.isEmpty()) {
			continue;
		}
		p.setCompositionMode(node->surface()->isOpaque()
			? QPainter::CompositionMode_Source
			: QPainter::CompositionMode_SourceOver);
		p.drawImage(
			rect,
			NormalizeAlpha(ImagePart(image, part)),
			source.translated(-part.topLeft()));
	}
	p.setCompositionMode(QPainter::CompositionMode_SourceOver);
	requestFrameCallbacks();
	syncPointer();
}

auto Compositor::Display::targets() const
-> std::vector<Target> {
	auto result = std::vector<Target>();
	const auto add = [&](not_null<SurfaceNode*> node, QPoint position) {
		result.push_back({ node, position });
	};
	if (_root) {
		_root->enumerate(add, _origin);
	}
	return result;
}

QRectF Compositor::Display::opaqueRect() const {
	auto result = QRectF();
	const auto factor = scale();
	for (const auto &[node, position] : targets()) {
		const auto surface = node->surface();
		if (!surface->hasContent() || !surface->isOpaque()) {
			continue;
		}
		const auto rect = QRectF(
			QPointF(position) * factor,
			QSizeF(surface->destinationSize()) * factor);
		if (rect.width() * rect.height() > result.width() * result.height()) {
			result = rect;
		}
	}
	return result;
}

std::optional<Compositor::Display::Target> Compositor::Display::targetAt(
		QPointF position) const {
	const auto list = targets();
	const auto point = position / scale();
	for (const auto &target : list | ranges::views::reverse) {
		const auto surface = target.node->surface();
		const auto local = point - QPointF(target.position);
		const auto size = QSizeF(surface->destinationSize());
		if (surface->hasContent()
				&& QRectF(QPointF(), size).contains(local)
				&& surface->inputRegionContains(local)) {
			return target;
		}
	}
	return std::nullopt;
}

std::optional<Compositor::Display::Target> Compositor::Display::targetFor(
		QWaylandView *view) const {
	if (!view) {
		return std::nullopt;
	}
	const auto list = targets();
	const auto i = ranges::find_if(list, [&](const Target &target) {
		return target.node->view() == view;
	});
	return (i != end(list)) ? std::make_optional(*i) : std::nullopt;
}

QWaylandView *Compositor::Display::viewAt(QPointF position) const {
	const auto target = targetAt(position);
	return target ? target->node->view().get() : nullptr;
}

Compositor::Display *Compositor::Display::pointerTarget(QPointF global) {
	const auto grab = _compositor->_private->grabDisplay.get();
	if (grab && grab->_grab) {
		return grab;
	}
	const auto pointer = _compositor->_private->pointerDisplay.get();
	auto display = pointer ? pointer : this;
	do {
		const auto widget = display->_widget->rpWidget();
		const auto top = widget->window();
		const auto position = widget->mapFromGlobal(global);
		const auto hit = top->childAt(top->mapFromGlobal(global));
		if ((pointer || widget->underMouse())
			&& QRectF(widget->rect()).contains(position)
			&& (hit ? hit : top) == widget
			&& display->viewAt(position)) {
			return display;
		}
	} while ((display = display->_parentDisplay.get()));
	return nullptr;
}

void Compositor::Display::update() {
	if (_held) {
		// Let the client draw the frame we are waiting for
		sendFrameCallbacks();
	} else if (_widget) {
		_widget->rpWidget()->update();
	}
}

void Compositor::Display::update(
		not_null<SurfaceNode*> node,
		const QRegion &region) {
	if (region.isEmpty()) {
		requestFrameCallbacks();
		syncPointer();
		return;
	}
	const auto list = targets();
	const auto i = ranges::find(list, node, &Target::node);
	if (_held || !_widget || i == end(list)) {
		update();
		return;
	}
	const auto factor = scale();
	auto dirty = QRegion();
	for (const auto &rect : region) {
		dirty += QRectF(
			QPointF(rect.topLeft() + i->position) * factor,
			QSizeF(rect.size()) * factor
		).toAlignedRect();
	}
	const auto widget = _widget->rpWidget();
	if (!dirty.intersects(widget->rect())) {
		requestFrameCallbacks();
		syncPointer();
		return;
	}
	widget->update(dirty);
}

void Compositor::Display::destroyTexture(not_null<SurfaceNode*> node) {
	const auto i = _textures.find(node.get());
	if (i == end(_textures)) {
		return;
	}
	const auto widget = static_cast<QOpenGLWidget*>(_widget->rpWidget());
	widget->makeCurrent();
	const auto context = widget->context();
	i->second.texture.destroy(
		(widget->isValid() && QOpenGLContext::currentContext() == context)
			? context->functions()
			: nullptr);
	widget->doneCurrent();
	_textures.erase(i);
}

void Compositor::Display::updateFractional() {
	const auto surface = _root ? _root->surface() : nullptr;
	const auto scales = (surface && _compositor)
		? _compositor->_private->fractionalScales.get()
		: nullptr;
	// Clients with fractional scale lay out in our logical pixels
	_fractional = scales && scales->tracks(surface);
	update();
}

void Compositor::Display::updateScale(qreal scale) {
	_scale = scale;
	if (_root) {
		_root->enumerateSurfaces([=](not_null<QWaylandSurface*> surface) {
			sendPreferredScale(surface);
		});
	}
	// A named cursor shape has no surface to rescale
	if (_compositor
		&& _compositor->_private->cursorDisplay.get() == this
		&& _compositor->_private->cursorView.surface()) {
		_compositor->_private->updateCursor();
	}
	update();
}

void Compositor::Display::sendPreferredScale(
		not_null<QWaylandSurface*> surface) {
	const auto scales = _compositor
		? _compositor->_private->fractionalScales.get()
		: nullptr;
	if (scales && _widget) {
		// Buffer pixels per surface unit
		const auto ratio = _widget->rpWidget()->devicePixelRatio();
		scales->setScale(surface, ratio * scale());
	}
}

void Compositor::Display::requestFrameCallbacks() {
	const auto window = _widget->rpWidget()->window()->windowHandle();
	if (!window) {
		sendFrameCallbacks();
		return;
	}
	_frames.request(window);
}

void Compositor::Display::sendFrameCallbacks() {
	if (_output) {
		_output->frameStarted();
		_output->sendFrameCallbacks();
	}
}

void Compositor::Display::syncPointer() {
	const auto seat = _compositor ? _compositor->defaultSeat() : nullptr;
	if (!seat) {
		return;
	}
	const auto drag = dataDevices();
	const auto grab = _compositor->_private->grabDisplay.get();
	if (QGuiApplication::mouseButtons()
		|| (drag && (drag->dragging() || drag->dragTarget()))
		|| (grab && grab->_grab)) {
		return;
	}
	const auto global = _compositor->_private->pointerGlobal.value_or(
		QPointF(QCursor::pos()));
	const auto display = pointerTarget(global);
	if (!display) {
		seat->setMouseFocus(nullptr);
		return;
	}
	const auto widget = display->_widget->rpWidget();
	const auto position = widget->mapFromGlobal(global);
	const auto target = display->targetAt(position);
	const auto pointer = seat->pointer();
	const auto same = target
		&& pointer
		&& (target->node->view() == seat->mouseFocus())
		&& (position / display->scale() - QPointF(target->position)
			== pointer->currentLocalPosition());
	if (!same) {
		display->sendLocalMouseMove(seat, position);
	}
}

void Compositor::Display::sendMouseMove(
		not_null<QWaylandSeat*> seat,
		QPointF global) {
	if (const auto display = pointerTarget(global)) {
		const auto widget = display->_widget->rpWidget();
		display->sendLocalMouseMove(seat, widget->mapFromGlobal(global));
		return;
	}
	seat->setMouseFocus(nullptr);
}

void Compositor::Display::sendLocalMouseMove(
		not_null<QWaylandSeat*> seat,
		QPointF position) {
	const auto target = _grab ? targetFor(_grab) : targetAt(position);
	if (target) {
		const auto point = position / scale();
		seat->sendMouseMoveEvent(
			target->node->view(),
			point - QPointF(target->position),
			point);
	}
}

DataDeviceManager *Compositor::Display::dataDevices() const {
	return _compositor ? _compositor->_private->dataDevices.get() : nullptr;
}

void Compositor::Display::sendDragMove(
		not_null<DataDeviceManager*> drag,
		not_null<QDropEvent*> e) {
	const auto position = e->position();
	const auto target = targetAt(position);
	const auto point = position / scale();
	drag->dragMove(
		target ? target->node->surface() : nullptr,
		target ? (point - QPointF(target->position)) : QPointF(),
		e->mimeData(),
		e->possibleActions());
}

void Compositor::Display::releaseGrab(not_null<QWaylandSeat*> seat) {
	if (_grab) {
		const auto buttons = QGuiApplication::mouseButtons();
		for (auto bit = 1u; bit <= uint(Qt::MaxMouseButton); bit <<= 1) {
			const auto button = Qt::MouseButton(bit);
			if (buttons.testFlag(button)) {
				seat->sendMouseReleaseEvent(button);
			}
		}
		_compositor->_private->pressedButtons = {};
	}
	cancelTouch(seat);
	if (targetFor(seat->mouseFocus())) {
		seat->setMouseFocus(nullptr);
	}
	_grab = nullptr;
}

void Compositor::Display::releaseButtons(not_null<QWaylandSeat*> seat) {
	auto &pressed = _compositor->_private->pressedButtons;
	for (auto bit = 1u; bit <= uint(Qt::MaxMouseButton); bit <<= 1) {
		const auto button = Qt::MouseButton(bit);
		if (pressed.testFlag(button)) {
			seat->sendMouseReleaseEvent(button);
		}
	}
	pressed = {};
	_grab = nullptr;
}

void Compositor::Display::dropGrab() {
	_grab = nullptr;
}

void Compositor::Display::cancelTouch(not_null<QWaylandSeat*> seat) {
	if (const auto client = _touchClient.data()) {
		seat->sendTouchCancelEvent(client);
	}
	_touches.clear();
	_touchClient = nullptr;
}

bool Compositor::Display::touching() const {
	return !_touches.empty();
}

bool Compositor::Display::holdsPointerGrab(QWaylandSurface *surface) const {
	return surface && _grab && (_grab->surface() == surface);
}

bool Compositor::Display::holdsTouchGrab(QWaylandSurface *surface) const {
	const auto touched = [&](const auto &touch) {
		const auto &view = touch.second;
		return surface && view && (view->surface() == surface);
	};
	return ranges::any_of(_touches, touched);
}

base::EventFilterResult Compositor::Display::filterEvent(
		not_null<QEvent*> e) {
	if (e->type() == QEvent::Show) {
		trackWindow();
	}
	const auto seat = (_compositor && _root)
		? _compositor->defaultSeat()
		: nullptr;
	if (!seat) {
		return base::EventFilterResult::Continue;
	}
	switch (e->type()) {
	case QEvent::MouseButtonPress:
	case QEvent::MouseButtonDblClick: {
		const auto event = static_cast<QMouseEvent*>(e.get());
		const auto global = event->globalPosition();
		const auto display = pointerTarget(global);
		if (!display) {
			if (_widget->rpWidget()->windowType() != Qt::Popup) {
				return base::EventFilterResult::Continue;
			}
			auto popup = this;
			while (popup) {
				const auto raw = popup->_widget->rpWidget();
				if (raw->windowType() == Qt::Popup) {
					raw->close();
				}
				popup = popup->_parentDisplay.get();
			}
			return base::EventFilterResult::Cancel;
		}
		if (!display->_grab) {
			const auto widget = display->_widget->rpWidget();
			display->_grab = display->viewAt(widget->mapFromGlobal(global));
		}
		_compositor->_private->grabDisplay = base::make_weak(display);
		sendMouseMove(seat, global);
		auto &pressed = _compositor->_private->pressedButtons;
		if (pressed.testFlag(event->button())) {
			// The host broke the implicit grab without a release
			seat->sendMouseReleaseEvent(event->button());
		}
		pressed |= event->button();
		seat->sendMousePressEvent(event->button());
		return base::EventFilterResult::Cancel;
	}
	case QEvent::MouseMove: {
		const auto event = static_cast<QMouseEvent*>(e.get());
		if (_grab && event->buttons() == Qt::NoButton) {
			releaseButtons(seat);
		}
		const auto drag = dataDevices();
		if (!drag || !drag->dragging()) {
			sendMouseMove(seat, event->globalPosition());
		}
		return base::EventFilterResult::Cancel;
	}
	case QEvent::MouseButtonRelease: {
		const auto event = static_cast<QMouseEvent*>(e.get());
		const auto global = event->globalPosition();
		const auto display = pointerTarget(global);
		const auto drag = dataDevices();
		auto &pressed = _compositor->_private->pressedButtons;
		const auto forwarded = pressed.testFlag(event->button());
		pressed &= ~event->button();
		if (drag && drag->dragging()) {
			return base::EventFilterResult::Cancel;
		} else if (forwarded) {
			seat->sendMouseReleaseEvent(event->button());
		}
		if (event->buttons() == Qt::NoButton) {
			if (display) {
				display->_grab = nullptr;
			}
			sendMouseMove(seat, global);
		}
		return base::EventFilterResult::Cancel;
	}
	case QEvent::Enter: {
		const auto event = static_cast<QEnterEvent*>(e.get());
		if (_grab && QGuiApplication::mouseButtons() == Qt::NoButton) {
			releaseButtons(seat);
		}
		sendMouseMove(seat, event->globalPosition());
		return base::EventFilterResult::Continue;
	}
	case QEvent::Leave: {
		if (!_grab && targetFor(seat->mouseFocus())) {
			seat->setMouseFocus(nullptr);
		}
		return base::EventFilterResult::Continue;
	}
	case QEvent::Wheel: {
		const auto event = static_cast<QWheelEvent*>(e.get());
		const auto global = event->globalPosition();
		sendMouseMove(seat, global);
		if (!pointerTarget(global)) {
			return base::EventFilterResult::Continue;
		}
		const auto delta = event->angleDelta();
		if (delta.x()) {
			seat->sendMouseWheelEvent(Qt::Horizontal, delta.x());
		}
		if (delta.y()) {
			seat->sendMouseWheelEvent(Qt::Vertical, delta.y());
		}
		return base::EventFilterResult::Cancel;
	}
	case QEvent::KeyPress:
	case QEvent::KeyRelease: {
		const auto event = static_cast<QKeyEvent*>(e.get());
		const auto press = (e->type() == QEvent::KeyPress);
		auto &pressed = _compositor->_private->pressedKeys;
		const auto keyboard = seat->keyboard();
		const auto native = event->nativeScanCode();
		const auto code = (native || !keyboard)
			? native
			: keyboard->keyToScanCode(event->key());
		if (event->isAutoRepeat() || (!press && !pressed.remove(code))) {
			return base::EventFilterResult::Cancel;
		}
		const auto focus = press || !seat->keyboardFocus();
		if (!focus || seat->setKeyboardFocus(_root->surface())) {
			if (press) {
				pressed.emplace(code);
			}
			seat->sendFullKeyEvent(event);
		}
		return base::EventFilterResult::Cancel;
	}
	case QEvent::FocusIn: {
		seat->setKeyboardFocus(_root->surface());
		return base::EventFilterResult::Continue;
	}
	case QEvent::FocusOut: {
		if (seat->keyboardFocus() == _root->surface()) {
			seat->setKeyboardFocus(nullptr);
		}
		return base::EventFilterResult::Continue;
	}
	case QEvent::Hide: {
		releaseGrab(seat);
		return base::EventFilterResult::Continue;
	}
	case QEvent::TouchBegin:
	case QEvent::TouchUpdate:
	case QEvent::TouchEnd: {
		const auto event = static_cast<QTouchEvent*>(e.get());
		const auto receiver = event->target();
		const auto widget = _widget->rpWidget();
		if (receiver != widget
			&& receiver != widget->window()->windowHandle()) {
			const auto owner = _compositor->_private->touchDisplay.get();
			const auto raw = owner ? owner->_widget->rpWidget() : nullptr;
			if (raw
				&& owner->touching()
				&& receiver == raw->window()->windowHandle()) {
				return owner->filterEvent(e);
			}
			return base::EventFilterResult::Continue;
		}
		const auto &points = event->points();
		for (const auto &point : points) {
			if (point.state() != QEventPoint::Pressed) {
				continue;
			} else if (const auto view = viewAt(
					widget->mapFromGlobal(point.globalPosition()))) {
				_touches[point.id()] = view;
				_touchClient = view->surface()->client();
				_compositor->_private->touchDisplay = base::make_weak(this);
			}
		}
		if (_parentDisplay && !_touchClient) {
			// Qt closes popups on mouse events made of unaccepted touch
			return base::EventFilterResult::Continue;
		}
		const auto drag = dataDevices();
		const auto client = (drag && drag->dragging())
			? nullptr
			: _touchClient.data();
		const auto lost = [&](const auto &pair) {
			return !targetFor(pair.second);
		};
		if (client && ranges::any_of(_touches, lost)) {
			cancelTouch(seat);
		} else if (client) {
			for (const auto &point : points) {
				const auto i = _touches.find(point.id());
				if (i == end(_touches)) {
					continue;
				}
				const auto target = targetFor(i->second);
				const auto position = widget->mapFromGlobal(
					point.globalPosition());
				seat->sendTouchPointEvent(
					target->node->surface(),
					point.id(),
					position / scale() - QPointF(target->position),
					Qt::TouchPointState(point.state()));
			}
			seat->sendTouchFrameEvent(client);
		}
		for (const auto &point : points) {
			if (point.state() == QEventPoint::Released) {
				_touches.remove(point.id());
			}
		}
		if (e->type() == QEvent::TouchEnd) {
			_touches.clear();
			_touchClient = nullptr;
		}
		e->accept();
		return base::EventFilterResult::Cancel;
	}
	case QEvent::TouchCancel: {
		cancelTouch(seat);
		return base::EventFilterResult::Cancel;
	}
	case QEvent::DragEnter:
	case QEvent::DragMove: {
		const auto drag = dataDevices();
		if (!drag) {
			return base::EventFilterResult::Continue;
		}
		const auto event = static_cast<QDragMoveEvent*>(e.get());
		sendDragMove(drag, event);
		const auto action = drag->dragAction();
		if (action != Qt::IgnoreAction) {
			event->setDropAction(action);
			event->accept();
		} else if (e->type() == QEvent::DragEnter) {
			event->acceptProposedAction();
		} else {
			event->ignore();
		}
		return base::EventFilterResult::Cancel;
	}
	case QEvent::DragLeave: {
		if (const auto drag = dataDevices()) {
			drag->dragLeave();
		}
		return base::EventFilterResult::Cancel;
	}
	case QEvent::Drop: {
		const auto drag = dataDevices();
		if (!drag) {
			return base::EventFilterResult::Continue;
		}
		const auto event = static_cast<QDropEvent*>(e.get());
		sendDragMove(drag, event);
		const auto action = drag->drop(event->mimeData());
		if (action != Qt::IgnoreAction) {
			event->setDropAction(action);
			event->accept();
		} else {
			event->ignore();
		}
		return base::EventFilterResult::Cancel;
	}
	default:
		return base::EventFilterResult::Continue;
	}
}

void Compositor::Display::trackWindow() {
	const auto window = _widget->rpWidget()->window()->windowHandle();
	const auto popup = (_parentDisplay.get() != nullptr);
	const auto filter = [=](not_null<QEvent*> e) {
		const auto pointer = _compositor
			? &_compositor->_private->pointerDisplay
			: nullptr;
		if (_compositor && e->isSinglePointEvent()) {
			// QCursor::pos() drops the fraction of the position
			const auto event = static_cast<QSinglePointEvent*>(e.get());
			_compositor->_private->pointerGlobal = event->globalPosition();
		}
		switch (e->type()) {
		case QEvent::TouchBegin:
		case QEvent::TouchUpdate:
		case QEvent::TouchEnd:
		case QEvent::TouchCancel:
			// Qt makes mouse events of touch while any popup is open
			return popup
				? filterEvent(e)
				: base::EventFilterResult::Continue;
		case QEvent::Enter:
			if (pointer) {
				*pointer = base::make_weak(this);
			}
			break;
		case QEvent::Leave:
			if (pointer && pointer->get() == this) {
				*pointer = nullptr;
			}
			break;
		case QEvent::WindowBlocked:
			// Qt sends no drag moves or leave to a blocked window
			leaveDrag();
			break;
		default:
			// Qt hands an open Qt::Popup mouse events of other windows
			if (pointer
				&& e->isSinglePointEvent()
				&& window->type() != Qt::Popup) {
				*pointer = base::make_weak(this);
			}
			break;
		}
		return base::EventFilterResult::Continue;
	};
	_windowFilter.reset(base::install_event_filter(window, filter));
}

void Compositor::Display::leaveDrag() {
	const auto drag = dataDevices();
	const auto dragged = drag ? drag->dragTarget() : nullptr;
	const auto owned = [&](const Target &target) {
		return target.node->surface() == dragged;
	};
	if (dragged && ranges::any_of(targets(), owned)) {
		drag->dragLeave();
	}
}

Compositor::Chrome::Chrome(
		not_null<QWaylandXdgSurface*> xdgSurface,
		not_null<Display*> display,
		base::unique_qptr<QWidget> window)
: _xdgSurface(xdgSurface)
, _display(base::make_weak(display))
, _window(std::move(window)) {
	display->setSurface(xdgSurface->surface());
	trackGeometry(xdgSurface, display);
	trackUnmap(xdgSurface);
	if (const auto toplevel = xdgSurface->toplevel()) {
		trackToplevel(toplevel, display);
	}
	if (_window) {
		setupWindow(xdgSurface);
	}
}

Compositor::Chrome::~Chrome() {
	if (const auto display = _display.get()) {
		display->setSurface(nullptr);
	}
}

Compositor::Display *Compositor::Chrome::display() const {
	return _display.get();
}

bool Compositor::Chrome::dismissed() const {
	return _dismissed;
}

QPoint Compositor::Chrome::geometryPosition() const {
	const auto display = _display.get();
	if (!display || !_xdgSurface->popup()) {
		return QPoint();
	}
	const auto position = WindowGeometry(_xdgSurface).topLeft();
	return (QPointF(position) * display->scale()).toPoint();
}

rpl::producer<> Compositor::Chrome::surfaceCompleted() const {
	return _completed.value() | rpl::filter(rpl::mappers::_1) | rpl::to_empty;
}

rpl::lifetime &Compositor::Chrome::lifetime() {
	return _lifetime;
}

void Compositor::Chrome::trackGeometry(
		not_null<QWaylandXdgSurface*> xdgSurface,
		not_null<Display*> display) {
	auto geometries = rpl::single(rpl::empty) | rpl::then(
		rpl::merge(
			base::qt_signal_producer(
				xdgSurface->surface(),
				&QWaylandSurface::hasContentChanged),
			base::qt_signal_producer(
				xdgSurface->surface(),
				&QWaylandSurface::destinationSizeChanged),
			base::qt_signal_producer(
				xdgSurface.get(),
				&QWaylandXdgSurface::windowGeometryChanged))
	) | rpl::map([=] {
		return xdgSurface->surface()->hasContent()
			? SurfaceGeometry{
				.window = WindowGeometry(xdgSurface),
				.surface = xdgSurface->surface()->destinationSize(),
			}
			: SurfaceGeometry();
	}) | rpl::distinct_until_changed();

	rpl::combine(
		std::move(geometries),
		display->scaleValue()
	) | rpl::filter([=](const SurfaceGeometry &geometry, qreal) {
		return geometry.window.isValid() && !geometry.surface.isEmpty();
	}) | rpl::on_next([=](const SurfaceGeometry &geometry, qreal scale) {
		const auto popup = xdgSurface->popup();
		const auto origin = popup ? QPoint() : -geometry.window.topLeft();
		if (const auto current = _display.get()) {
			current->setOrigin(origin);
		}

		if (_window && popup) {
			updatePopupWindow(geometry, scale);
		} else if (_window) {
			followClient();
		}

		_completed = true;
	}, _lifetime);
}

void Compositor::Chrome::trackUnmap(
		not_null<QWaylandXdgSurface*> xdgSurface) {
	const auto surface = xdgSurface->surface();
	const auto toplevel = QPointer(xdgSurface->toplevel());
	base::qt_signal_producer(
		surface,
		&QWaylandSurface::redraw
	) | rpl::filter([=] {
		return !surface->hasContent();
	}) | rpl::on_next([=] {
		if (const auto strong = toplevel.data()) {
			if (_completed.current()) {
				_completed = false;
				_unmapped = true;
				setHeld(false);
				if (_window) {
					_window->hide();
				}
			} else if (base::take(_unmapped)) {
				sendConfigure(strong);
			}
		} else if (_window && _completed.current() && !_dismissed) {
			_window->close();
		}
	}, _lifetime);
}

void Compositor::Chrome::updatePopupWindow(
		const SurfaceGeometry &geometry,
		qreal scale) {
	const auto size = QSizeF(geometry.surface) * scale;
	const auto full = QRect(QPoint(), size.toSize());
	const auto content = QRectF(
		QPointF(geometry.window.topLeft()) * scale,
		QSizeF(geometry.window.size()) * scale
	).toRect();
	_window->createWinId();
	Ui::Platform::SetWindowMargins(
		_window.get(),
		QMargins(
			content.left(),
			content.top(),
			full.right() - content.right(),
			full.bottom() - content.bottom()));
	_window->resize(full.size());
	_window->windowHandle()->setMask(content);
}

void Compositor::Chrome::trackToplevel(
		not_null<QWaylandXdgToplevel*> toplevel,
		not_null<Display*> display) {
	const auto widget = display->widget();
	const auto sizes = [=] {
		return rpl::combine(
			widget->sizeValue(),
			display->scaleValue()
		) | rpl::map([](const QSize &size, qreal scale) {
			return (QSizeF(size) / scale).toSize();
		});
	};
	auto surfaceSizes = rpl::producer<QSize>();
	if (_window) {
		toplevel->sendFullscreen(QSize(0, 0));
		surfaceSizes = surfaceCompleted(
		) | rpl::take(1) | rpl::map(sizes) | rpl::flatten_latest();
	} else {
		surfaceSizes = sizes();
	}
	const auto weak = QPointer<QWaylandXdgToplevel>(toplevel.get());
	std::move(
		surfaceSizes
	) | rpl::filter([=](const QSize &size) {
		return weak && !size.isEmpty();
	}) | rpl::on_next([=](const QSize &size) {
		if (_following) {
			return;
		}
		weak->sendFullscreen(size);
		if (_window && _window->isVisible()) {
			// Commit only once the client has drawn the new size
			setHeld(true);
		}
	}, _lifetime);

	if (_window) {
		trackSizeLimits(toplevel, display);

		base::qt_signal_producer(
			_xdgSurface->surface(),
			&QWaylandSurface::redraw
		) | rpl::filter([=] {
			return _held;
		}) | rpl::on_next([=] {
			followClient();
			setHeld(false);
		}, _lifetime);
	}

	rpl::merge(
		base::qt_signal_producer(
			toplevel.get(),
			&QWaylandXdgToplevel::setFullscreen
		) | rpl::to_empty,
		base::qt_signal_producer(
			toplevel.get(),
			&QWaylandXdgToplevel::unsetFullscreen
		),
		base::qt_signal_producer(
			toplevel.get(),
			&QWaylandXdgToplevel::setMaximized
		),
		base::qt_signal_producer(
			toplevel.get(),
			&QWaylandXdgToplevel::unsetMaximized
		)
	) | rpl::on_next([=] {
		sendConfigure(toplevel);
	}, _lifetime);
}

void Compositor::Chrome::sendConfigure(
		not_null<QWaylandXdgToplevel*> toplevel) {
	const auto current = _display.get();
	if (!current) {
		return;
	} else if (_window && !_completed.current()) {
		toplevel->sendFullscreen(QSize(0, 0));
		return;
	}
	const auto raw = current->widget()->rpWidget();
	const auto size = QSizeF(raw->size()) / current->scale();
	toplevel->sendFullscreen(size.toSize());
}

void Compositor::Chrome::trackSizeLimits(
		not_null<QWaylandXdgToplevel*> toplevel,
		not_null<Display*> display) {
	const auto weak = QPointer<QWaylandXdgToplevel>(toplevel.get());
	rpl::combine(
		rpl::single(rpl::empty) | rpl::then(rpl::merge(
			base::qt_signal_producer(
				toplevel.get(),
				&QWaylandXdgToplevel::minSizeChanged),
			base::qt_signal_producer(
				toplevel.get(),
				&QWaylandXdgToplevel::maxSizeChanged))),
		display->scaleValue()
	) | rpl::filter([=] {
		return weak != nullptr;
	}) | rpl::on_next([=](rpl::empty_value, qreal scale) {
		_window->setMinimumSize(
			weak->minSize().expandedTo(QSize(0, 0)) * scale);
		const auto max = weak->maxSize().expandedTo(QSize(0, 0)) * scale;
		const auto side = [](int value) {
			return value ? value : QWIDGETSIZE_MAX;
		};
		_window->setMaximumSize(side(max.width()), side(max.height()));
	}, _lifetime);
}

void Compositor::Chrome::setHeld(bool held) {
	_held = held;
	if (const auto display = _display.get()) {
		display->setHeld(held);
	}
}

void Compositor::Chrome::followClient() {
	const auto display = _display.get();
	if (!display) {
		return;
	}
	const auto geometry = QSizeF(WindowGeometry(_xdgSurface).size());
	const auto size = (geometry * display->scale()).toSize();
	if (size.isEmpty() || _window->size() == size) {
		return;
	} else if (_window->isVisible()) {
		setHeld(true);
	}
	_following = true;
	_window->resize(size);
	_following = false;
}

void Compositor::Chrome::setupWindow(
		not_null<QWaylandXdgSurface*> xdgSurface) {
	const auto toplevel = QPointer(xdgSurface->toplevel());
	const auto popup = QPointer(xdgSurface->popup());
	const auto filter = [=](not_null<QEvent*> e) {
		if (e->type() != QEvent::Close) {
			return base::EventFilterResult::Continue;
		} else if (toplevel) {
			e->ignore();
			toplevel->sendClose();
			return base::EventFilterResult::Cancel;
		} else if (popup) {
			_dismissed = true;
			popup->sendPopupDone();
		}
		return base::EventFilterResult::Continue;
	};
	base::install_event_filter(_window.get(), filter);

	if (!toplevel) {
		return;
	}
	rpl::single(rpl::empty) | rpl::then(
		base::qt_signal_producer(
			toplevel.data(),
			&QWaylandXdgToplevel::titleChanged)
	) | rpl::map([=] {
		return toplevel->title();
	}) | rpl::on_next([=](const QString &title) {
		_window->setWindowTitle(title);
	}, _lifetime);
}

void Compositor::Private::Log(
		void *data,
		wl_protocol_logger_type direction,
		const wl_protocol_logger_message *message) {
	if (direction == WL_PROTOCOL_LOGGER_REQUEST) {
		static_cast<Private*>(data)->request(message);
	}
}

void Compositor::Private::request(
		not_null<const wl_protocol_logger_message*> message) {
	const auto resource = message->resource;
	const auto client = wl_resource_get_client(resource);
	const auto type = std::string_view(wl_resource_get_class(resource));
	const auto name = std::string_view(message->message->name);
	if (type == "xdg_surface" && name == "get_popup") {
		auto i = popupSurfaces.begin();
		while (i != popupSurfaces.end()) {
			if (i->second) {
				++i;
			} else {
				i = popupSurfaces.erase(i);
			}
		}
		const auto id = message->arguments[0].n;
		const auto xdgSurface = QWaylandXdgSurface::fromResource(resource);
		popupSurfaces[{ client, id }] = xdgSurface;
	} else if (type == "xdg_popup" && name == "grab") {
		const auto id = wl_resource_get_id(resource);
		const auto xdgSurface = popupSurfaces.take({ client, id });
		const auto i = xdgSurface
			? chromes.find(xdgSurface->data())
			: chromes.end();
		const auto display = (i != chromes.end())
			? i->second->display()
			: nullptr;
		if (display) {
			display->widget()->rpWidget()->setWindowFlags(Qt::Popup);
		}
	} else if (type == "wl_surface"
			&& (name == "damage" || name == "damage_buffer")) {
		if (const auto surface = QWaylandSurface::fromResource(resource)) {
			auto &damage = damages[surface];
			auto &region = (name == "damage")
				? damage.surface
				: damage.buffer;
			region += DamageRect(message->arguments);
		}
	}
}

not_null<Compositor::Display*> Compositor::Private::createDisplay(
		QWidget *parent,
		Output *output) {
	auto renderer = std::make_unique<Display>(compositor, output);
	const auto result = renderer.get();
	const auto backend = gpu
		? Ui::GL::Backend::OpenGL
		: Ui::GL::Backend::Raster;
	auto surface = Ui::GL::CreateSurface(
		parent,
		{ .renderer = std::move(renderer), .backend = backend });
	result->attach(surface.release());
	return result;
}

not_null<Compositor::Chrome*> Compositor::Private::addChrome(
		not_null<QWaylandXdgSurface*> xdgSurface,
		not_null<Display*> display,
		base::unique_qptr<QWidget> window) {
	const auto remove = [=] { chromes.take(xdgSurface); };
	QObject::connect(xdgSurface, &QObject::destroyed, &shell, remove);
	const auto role = xdgSurface->toplevel()
		? static_cast<QObject*>(xdgSurface->toplevel())
		: xdgSurface->popup();
	if (role) {
		QObject::connect(role, &QObject::destroyed, &shell, remove);
	}
	auto chrome = std::make_unique<Chrome>(
		xdgSurface,
		display,
		std::move(window));
	const auto result = chrome.get();
	chromes.emplace(xdgSurface, std::move(chrome));
	return result;
}

void Compositor::Private::trackSurface(not_null<QWaylandSurface*> surface) {
	auto &owned = states[surface.get()];
	owned = std::make_unique<SurfaceState>();
	const auto state = owned.get();
	state->stack.push_back(surface.get());
	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::childAdded
	) | rpl::on_next([=](QWaylandSurface *child) {
		std::erase_if(state->stack, [=](const auto &known) {
			return !known || (known == child);
		});
		state->stack.push_back(child);
	}, state->lifetime);
	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::parentChanged
	) | rpl::on_next([=](QWaylandSurface *parent, QWaylandSurface *) {
		state->parent = parent;
		state->position = QPoint();
		for (const auto &[other, known] : states) {
			if (other != parent && other != surface.get()) {
				std::erase(known->stack, surface.get());
			}
		}
	}, state->lifetime);
	const auto restack = [=](QWaylandSurface *sibling, bool above) {
		const auto i = states.find(state->parent.data());
		if (i != end(states)) {
			RestackState(i->second.get(), surface, sibling, above);
		}
	};
	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::subsurfacePlaceAbove
	) | rpl::on_next([=](QWaylandSurface *sibling) {
		restack(sibling, true);
	}, state->lifetime);
	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::subsurfacePlaceBelow
	) | rpl::on_next([=](QWaylandSurface *sibling) {
		restack(sibling, false);
	}, state->lifetime);
	base::qt_signal_producer(
		surface.get(),
		&QWaylandSurface::subsurfacePositionChanged
	) | rpl::on_next([=](const QPoint &position) {
		state->position = position;
	}, state->lifetime);
	QObject::connect(
		surface.get(),
		&QWaylandSurface::surfaceDestroyed,
		&shell,
		[=] {
			states.remove(surface.get());
			damages.remove(surface.get());
		});
}

void Compositor::Private::toplevelCreated(
		not_null<QWaylandXdgSurface*> xdgSurface) {
	const auto embedded = display.get();
	if (embedded && !embedded->hasSurface()) {
		addChrome(xdgSurface, embedded, base::unique_qptr<QWidget>());
		return;
	}
	const auto own = createDisplay(nullptr, nullptr);
	const auto window = own->widget()->rpWidget();
	const auto chrome = addChrome(
		xdgSurface,
		own,
		base::unique_qptr<QWidget>(window));
	chrome->surfaceCompleted(
	) | rpl::on_next([=] {
		window->show();
	}, chrome->lifetime());
	trackParent(xdgSurface->toplevel(), window, chrome->lifetime());
}

void Compositor::Private::trackParent(
		not_null<QWaylandXdgToplevel*> toplevel,
		not_null<QWidget*> window,
		rpl::lifetime &lifetime) {
	rpl::single(rpl::empty) | rpl::then(
		base::qt_signal_producer(
			toplevel.get(),
			&QWaylandXdgToplevel::parentToplevelChanged)
	) | rpl::on_next([=] {
		const auto parent = toplevel->parentToplevel();
		const auto i = parent
			? chromes.find(parent->xdgSurface())
			: chromes.end();
		const auto display = (i != chromes.end())
			? i->second->display()
			: nullptr;
		const auto widget = display ? display->widget()->rpWidget() : nullptr;
		window->createWinId();
		window->windowHandle()->setTransientParent(widget
			? widget->window()->windowHandle()
			: nullptr);
	}, lifetime);

	rpl::single(rpl::empty) | rpl::then(
		base::qt_signal_producer(
			toplevel.get(),
			&QWaylandXdgToplevel::modalChanged)
	) | rpl::on_next([=] {
		window->setWindowModality(toplevel->isModal()
			? Qt::WindowModal
			: Qt::NonModal);
	}, lifetime);
}

void Compositor::Private::popupCreated(
		not_null<QWaylandXdgPopup*> popup,
		not_null<QWaylandXdgSurface*> xdgSurface) {
	const auto i = chromes.find(popup->parentXdgSurface());
	const auto parent = (i != chromes.end()) ? i->second->display() : nullptr;
	if (!parent || i->second->dismissed()) {
		popup->sendPopupDone();
		return;
	}
	const auto own = createDisplay(
		parent->widget()->rpWidget()->window(),
		parent->output());
	const auto window = own->widget()->rpWidget();
	window->setWindowFlags(Qt::ToolTip);
	window->setAttribute(Qt::WA_TranslucentBackground);
	own->setParentDisplay(parent);
	const auto chrome = addChrome(
		xdgSurface,
		own,
		base::unique_qptr<QWidget>(window));
	const auto weak = QPointer<QWaylandXdgPopup>(popup.get());
	chrome->surfaceCompleted() | rpl::on_next([=] {
		if (const auto strong = weak.data()) {
			showPopup(strong, chrome);
		}
	}, chrome->lifetime());
}

void Compositor::Private::showPopup(
		not_null<QWaylandXdgPopup*> popup,
		not_null<Chrome*> chrome) {
	const auto i = chromes.find(popup->parentXdgSurface());
	const auto parent = (i != chromes.end()) ? i->second.get() : nullptr;
	const auto display = parent ? parent->display() : nullptr;
	const auto own = chrome->display();
	if (!display || !own || parent->dismissed()) {
		popup->sendPopupDone();
		return;
	}
	const auto widget = display->widget()->rpWidget();
	const auto scale = display->scale();
	const auto origin = parent->geometryPosition();
	const auto window = own->widget()->rpWidget();
#ifndef DESKTOP_APP_DISABLE_PRIVATE_QT_API
	const auto anchorRect = popup->anchorRect();
	const auto anchorSize = QSizeF(anchorRect.size()) * scale;
	const auto anchor = QRect(
		(QPointF(anchorRect.topLeft()) * scale).toPoint(),
		anchorSize.toSize().expandedTo(QSize(1, 1)));
	const auto offset = QPointF(popup->offset()) * scale;
	const auto handle = window->windowHandle();
	handle->setProperty(
		"_q_waylandPopupAnchorRect",
		anchor.translated(widget->mapTo(widget->window(), origin)));
	handle->setProperty(
		"_q_waylandPopupAnchor",
		QVariant::fromValue(popup->anchorEdges()));
	handle->setProperty(
		"_q_waylandPopupGravity",
		QVariant::fromValue(popup->gravityEdges()));
	handle->setProperty(
		"_q_waylandPopupConstraintAdjustment",
		ConstraintAdjustment(popup));
	handle->setProperty("_q_waylandPopupOffset", offset.toPoint());
#endif // !DESKTOP_APP_DISABLE_PRIVATE_QT_API

	const auto position = QPointF(popup->unconstrainedPosition()) * scale;
	window->move(widget->mapToGlobal(origin)
		+ position.toPoint()
		- chrome->geometryPosition());
	const auto grab = grabDisplay.get();
	if (grab && window->windowType() == Qt::Popup) {
		// A popup grab replaces the implicit one, like in compositors
		grab->dropGrab();
	}
	if (window->windowType() == Qt::Popup) {
		window->setFocus();
	}
	window->show();

	const auto sent = chrome->lifetime().make_state<QRect>(
		popup->unconstrainedPosition(),
		popup->positionerSize());
	const auto weak = QPointer<QWaylandXdgPopup>(popup);
	own->widget()->geometryValue() | rpl::on_next([=] {
		if (const auto strong = weak.data()) {
			sendPopupPlacement(strong, chrome, sent);
		}
	}, chrome->lifetime());
}

void Compositor::Private::sendPopupPlacement(
		not_null<QWaylandXdgPopup*> popup,
		not_null<Chrome*> chrome,
		not_null<QRect*> sent) {
	const auto i = chromes.find(popup->parentXdgSurface());
	const auto parent = (i != chromes.end()) ? i->second.get() : nullptr;
	const auto display = parent ? parent->display() : nullptr;
	const auto own = chrome->display();
	if (!display || !own) {
		return;
	}
	const auto widget = display->widget()->rpWidget();
	const auto window = own->widget()->rpWidget();
	const auto origin = widget->mapToGlobal(parent->geometryPosition());
	const auto content = window->mapToGlobal(chrome->geometryPosition());
	const auto relative = QPointF(content - origin) / display->scale();
	const auto position = relative.toPoint();

	const auto xdgSurface = popup->xdgSurface();
	const auto geometry = WindowGeometry(xdgSurface);
	const auto surface = xdgSurface->surface()->destinationSize();
	const auto requested = (QSizeF(surface) * own->scale()).toSize();
	const auto shadow = QSizeF(surface - geometry.size());
	const auto size = (window->size() != requested)
		? (QSizeF(window->size()) / own->scale() - shadow).toSize()
		: geometry.size();
	const auto placement = QRect(position, size);
	if (placement == *sent) {
		return;
	}
	*sent = placement;
	popup->sendConfigure(*sent);
}

auto Compositor::Private::displayFor(QWaylandView *view) const
-> Display* {
	for (const auto &[xdgSurface, chrome] : chromes) {
		const auto display = chrome->display();
		if (display && display->hasView(view)) {
			return display;
		}
	}
	return nullptr;
}

QWidget *Compositor::Private::widgetFor(QWaylandSurface *surface) const {
	for (const auto &[xdgSurface, chrome] : chromes) {
		if (xdgSurface->surface() == surface) {
			const auto display = chrome->display();
			return display ? display->widget()->rpWidget() : nullptr;
		}
	}
	return nullptr;
}

Compositor::Display *Compositor::Private::cursorTarget(
		not_null<QWaylandSeat*> seat,
		QWaylandClient *client) {
	const auto focus = seat->mouseFocus();
	const auto focused = focus ? focus->surface() : nullptr;
	const auto display = (focused && focused->client() == client)
		? displayFor(focus)
		: nullptr;
	if (display && cursorDisplay.get() != display) {
		resetCursor();
		cursorDisplay = base::make_weak(display);
	}
	return display;
}

void Compositor::Private::setupCursor(not_null<QWaylandSeat*> seat) {
	cursorShapes = std::make_unique<CursorShapeManager>(
		compositor->display(),
		[=](wl_client *client, Qt::CursorShape shape) {
			const auto wrapped = QWaylandClient::fromWlClient(
				compositor,
				client);
			setCursorShape(seat, shape, wrapped);
		});

	base::qt_signal_producer(
		seat.get(),
		&QWaylandSeat::cursorSurfaceRequested
	) | rpl::on_next([=](
			QWaylandSurface *surface,
			int hotspotX,
			int hotspotY,
			QWaylandClient *client) {
		setCursor(seat, surface, { hotspotX, hotspotY }, client);
	}, lifetime);

	base::qt_signal_producer(
		&cursorView,
		&QWaylandView::surfaceDestroyed
	) | rpl::on_next([=] {
		updateCursor();
	}, lifetime);

	base::qt_signal_producer(
		seat.get(),
		&QWaylandSeat::mouseFocusChanged
	) | rpl::on_next([=](QWaylandView *now, QWaylandView *) {
		const auto display = cursorDisplay.get();
		if (display && !display->hasView(now)) {
			resetCursor();
		}
	}, lifetime);
}

void Compositor::Private::setCursor(
		not_null<QWaylandSeat*> seat,
		QWaylandSurface *surface,
		QPoint hotspot,
		QWaylandClient *client) {
	const auto display = cursorTarget(seat, client);
	if (!display) {
		return;
	}
	cursorHotspot = hotspot;
	if (cursorView.output() != display->output()) {
		cursorView.setOutput(display->output());
		display->requestFrameCallbacks();
	}
	if (cursorView.surface() != surface) {
		cursorLifetime.destroy();
		cursorView.setSurface(surface);
		if (surface) {
			base::qt_signal_producer(
				surface,
				&QWaylandSurface::offsetForNextFrame
			) | rpl::on_next([=](const QPoint &offset) {
				cursorHotspot -= offset;
			}, cursorLifetime);

			base::qt_signal_producer(
				surface,
				&QWaylandSurface::redraw
			) | rpl::on_next([=] {
				updateCursor();
			}, cursorLifetime);
		}
	}
	updateCursor();
}

void Compositor::Private::setCursorShape(
		not_null<QWaylandSeat*> seat,
		Qt::CursorShape shape,
		QWaylandClient *client) {
	const auto display = cursorTarget(seat, client);
	if (!display) {
		return;
	}
	cursorLifetime.destroy();
	cursorView.setSurface(nullptr);
	display->widget()->rpWidget()->setCursor(shape);
}

void Compositor::Private::updateCursor() {
	const auto display = cursorDisplay.get();
	if (!display) {
		return;
	}
	const auto widget = display->widget()->rpWidget();
	const auto surface = cursorView.surface();
	if (!surface) {
		widget->setCursor(Qt::BlankCursor);
		return;
	} else if (fractionalScales) {
		fractionalScales->setScale(
			surface,
			std::ceil(widget->devicePixelRatio() * display->scale()));
	}
	cursorView.advance();
	display->requestFrameCallbacks();
	const auto buffer = cursorView.currentBuffer();
	const auto size = surface->destinationSize();
	if (!buffer.hasContent() || size.isEmpty()) {
		widget->setCursor(Qt::BlankCursor);
		return;
	}
	const auto source = SourceRect(surface);
	// Qt Wayland takes only a whole cursor buffer scale
	const auto ratio = std::ceil(std::max(source.width() / size.width(), 1.));
	// QCursor treats a negative hotspot as the image center
	const auto shift = QPoint(
		std::max(-cursorHotspot.x(), 0),
		std::max(-cursorHotspot.y(), 0));
	auto image = BufferImage(
		buffer,
		qobject_cast<QOpenGLWidget*>(widget),
		source,
		QRect(shift * ratio, size * ratio),
		(size + QSize(shift.x(), shift.y())) * ratio);
	if (image.isNull()) {
		widget->unsetCursor();
		return;
	}
	image.setDevicePixelRatio(ratio);
	const auto hotspot = cursorHotspot + shift;
	widget->setCursor(QCursor(
		QPixmap::fromImage(std::move(image)),
		hotspot.x(),
		hotspot.y()));
}

void Compositor::Private::resetCursor() {
	if (const auto display = cursorDisplay.get()) {
		display->widget()->rpWidget()->unsetCursor();
	}
	cursorDisplay = nullptr;
}

void Compositor::Private::startHostDrag() {
	const auto drag = dataDevices.get();
	const auto display = dragDisplay.get();
	const auto pressed = (display && dragByTouch)
		? display->touching()
		: (display && pressedButtons);
	if (hostDragRunning) {
		return;
	} else if (!drag || !drag->dragging()) {
		dragIconLifetime.destroy();
		dragIconWaited = false;
		trackDragIcon();
		return;
	} else if (!pressed || !drag->dragActions()) {
		drag->cancelDrag();
		if (display) {
			display->releaseGrab(compositor->defaultSeat());
		}
		trackDragIcon();
		return;
	}
	const auto icon = drag->dragIcon();
	if (icon && !icon->hasContent() && !dragIconWaited) {
		dragIconWaited = true;
		const auto guard = dragIconLifetime.make_state<base::has_weak_ptr>();
		const auto retry = [=] {
			InvokeQueued(
				compositor.get(),
				crl::guard(guard, [=] { startHostDrag(); }));
		};
		base::qt_signal_producer(
			icon,
			&QWaylandSurface::hasContentChanged
		) | rpl::on_next(retry, dragIconLifetime);
		base::call_delayed(kDragIconTimeout, guard, retry);
		return;
	}
	dragIconLifetime.destroy();
	dragIconWaited = false;
	hostDragRunning = true;

	const auto guard = QPointer<Compositor>(compositor.get());
	const auto qdrag = new QDrag(display->widget()->rpWidget());
	qdrag->setMimeData(drag->createDragData());
	const auto scale = display->scale();
	const auto widget = display->widget()->rpWidget();
	const auto window = widget->window()->windowHandle();
	// QT_WIDGETS_HIGHDPI_DOWNSCALE crops raster windows to window DPR.
	const auto visible = window
		? (window->devicePixelRatio() / widget->devicePixelRatio())
		: 1.;
	const auto hostScale = window
		? (window->devicePixelRatio()
			* window->screen()->logicalDotsPerInch()
			/ style::BaseDpi())
		: 1.;
	const auto pixmap = icon
		? SurfacePixmap(
			icon,
			qobject_cast<QOpenGLWidget*>(widget),
			scale,
			visible,
			hostScale)
		: QPixmap();
	if (!pixmap.isNull()) {
		qdrag->setPixmap(pixmap);
		qdrag->setHotSpot(
			(QPointF(-drag->dragIconOffset()) * scale).toPoint());
	}
	const auto actions = drag->dragActions();
	const auto result = qdrag->exec(
		actions,
		(actions & Qt::CopyAction) ? Qt::CopyAction : Qt::MoveAction);
	if (!guard) {
		return;
	}
	hostDragRunning = false;
	if (const auto drag = dataDevices.get()) {
		drag->dragFinished(result);
	}
	if (const auto display = dragDisplay.get()) {
		display->releaseGrab(compositor->defaultSeat());
	}
	trackDragIcon();
}

void Compositor::Private::trackDragIcon() {
	dragIconViewLifetime.destroy();
	const auto drag = dataDevices.get();
	const auto icon = (drag && drag->dragging()) ? drag->dragIcon() : nullptr;
	const auto display = icon ? dragDisplay.get() : nullptr;
	dragIconView.setSurface(display ? icon : nullptr);
	dragIconView.setOutput(display ? display->output() : nullptr);
	if (!display) {
		return;
	}
	display->sendPreferredScale(icon);
	// The output sends frame callbacks and enter only on display frames
	base::qt_signal_producer(
		icon,
		&QWaylandSurface::redraw
	) | rpl::on_next([=] {
		dragIconView.advance();
		if (const auto current = dragDisplay.get()) {
			current->requestFrameCallbacks();
		}
	}, dragIconViewLifetime);
}

Compositor::Compositor(const QByteArray &socketName, bool gpu)
: _private(std::make_unique<Private>(this, gpu)) {
	connect(
		this,
		&QWaylandCompositor::surfaceCreated,
		[=](QWaylandSurface *surface) {
			_private->trackSurface(surface);
		});

	connect(
		&_private->shell,
		&QWaylandXdgShell::toplevelCreated,
		[=](QWaylandXdgToplevel*, QWaylandXdgSurface *xdgSurface) {
			_private->toplevelCreated(xdgSurface);
		});

	connect(
		&_private->shell,
		&QWaylandXdgShell::popupCreated,
		[=](QWaylandXdgPopup *popup, QWaylandXdgSurface *xdgSurface) {
			_private->popupCreated(popup, xdgSurface);
		});

	const auto filter = [](
			const wl_client*,
			const wl_global *global,
			void *data) {
		const auto that = static_cast<const Private*>(data);
		const auto name = std::string_view(
			wl_global_get_interface(global)->name);
		if (name == "wl_data_device_manager") {
			return that->dataDevices
				&& (global == that->dataDevices->global());
		}
		return that->gpu
			|| (name != "wl_drm"
				&& name != "zwp_linux_dmabuf_v1"
				&& name != "wl_eglstream_display");
	};
	wl_display_set_global_filter(display(), filter, _private.get());

	setSocketName(socketName);
	create();

	_private->fractionalScales = std::make_unique<FractionalManager>(
		display(),
		[=] {
			const auto embedded = _private->display.get();
			return embedded
				? embedded->widget()->rpWidget()->devicePixelRatio()
				: 1.;
		});

	_private->foreignExporter = std::make_unique<ForeignExporter>(
		display(),
		[=](QWaylandSurface *surface) {
			return _private->widgetFor(surface);
		});

	const auto seat = defaultSeat();
	_private->dataDevices = std::make_unique<DataDeviceManager>(
		this,
		seat,
		[=] {
			const auto drag = _private->dataDevices.get();
			const auto origin = drag->dragOrigin();
			const auto pointer = _private->grabDisplay.get();
			const auto touch = _private->touchDisplay.get();
			const auto byPointer = pointer
				&& pointer->holdsPointerGrab(origin);
			const auto byTouch = touch && touch->holdsTouchGrab(origin);
			const auto display = byPointer
				? pointer
				: byTouch
				? touch
				: nullptr;
			if (!display) {
				drag->cancelDrag();
				return;
			}
			_private->dragDisplay = base::make_weak(display);
			_private->dragByTouch = !byPointer;
			seat->setMouseFocus(nullptr);
			// An earlier drag may have been cancelled while waiting
			auto &iconLifetime = _private->dragIconLifetime;
			iconLifetime.destroy();
			_private->dragIconWaited = false;
			_private->trackDragIcon();
			const auto guard = iconLifetime.make_state<base::has_weak_ptr>();
			InvokeQueued(
				this,
				crl::guard(guard, [=] { _private->startHostDrag(); }));
		});
	_private->setupCursor(seat);
}

Compositor::~Compositor() {
	wl_display_set_global_filter(display(), nullptr, nullptr);
	for (const auto client : clients()) {
		destroyClient(client);
	}
	for (const auto output : outputs()) {
		delete output;
	}
}

QWidget *Compositor::createWidget(QWidget *parent) {
	const auto display = _private->createDisplay(parent, nullptr);
	display->setBackground(_private->background);
	_private->display = base::make_weak(display);
	return display->widget()->rpWidget();
}

void Compositor::setBackground(QColor color) {
	_private->background = color;
	if (const auto display = _private->display.get()) {
		display->setBackground(color);
	}
}

} // namespace Webview
