/*
This file is part of DeltaGram Desktop, based on Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "deltagram/deltagram_music.h"

#include "base/flat_map.h"
#include "base/flat_set.h"
#include "base/timer.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_peer_id.h"
#include "data/data_session.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "mainwindow.h"
#include "media/audio/media_audio.h"
#include "media/media_common.h"
#include "media/player/media_player_instance.h"
#include "ui/effects/animations.h"
#include "ui/image/image.h"
#include "ui/rp_widget.h"
#include "ui/style/style_core_scale.h"
#include "ui/text/format_values.h"
#include "window/main_window.h"
#include "window/window_session_controller.h"
#include "styles/style_basic.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>
#include <QtGui/QLinearGradient>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QtEvents>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <cmath>

namespace DeltaGram::Music {
namespace {

using Media::Player::instance;
using Media::Player::TrackState;

constexpr auto kSong = AudioMsgId::Type::Song;
constexpr auto kPi = 3.14159265358979323846;

[[nodiscard]] int S(int value) {
	return style::ConvertScale(value);
}

[[nodiscard]] QColor Accent() {
	return QColor(255, 72, 110);
}

[[nodiscard]] QColor Blue() {
	return QColor(64, 152, 255);
}

[[nodiscard]] QColor White(int alpha = 255) {
	return QColor(255, 255, 255, alpha);
}

[[nodiscard]] QFont Font(int px, bool bold = false) {
	auto result = QFont(st::normalFont->f);
	result.setPixelSize(S(px));
	result.setBold(bold);
	return result;
}

enum class Tab {
	NowPlaying,
	Home,
	Search,
	Library,
	Playlists,
	Queue,
};

[[nodiscard]] QString TabName(Tab tab) {
	switch (tab) {
	case Tab::NowPlaying: return u"Now playing"_q;
	case Tab::Home: return u"Главная"_q;
	case Tab::Search: return u"Search"_q;
	case Tab::Library: return u"Библиотека"_q;
	case Tab::Playlists: return u"Плейлисты"_q;
	case Tab::Queue: return u"Queue"_q;
	}
	return QString();
}

struct Track {
	FullMsgId context;
	DocumentData *document = nullptr;
	QString title;
	QString performer;
	crl::time duration = 0;

	[[nodiscard]] explicit operator bool() const {
		return document != nullptr;
	}
};

struct LyricLine {
	crl::time start = 0;
	QString text;
};

struct Lyrics {
	enum class State {
		None,
		Loading,
		Synced,
		Plain,
		NotFound,
	};
	State state = State::None;
	std::vector<LyricLine> lines;
};

struct Row {
	QString text;
	int width = 0;
};

[[nodiscard]] std::pair<QString, QString> SongNames(
		not_null<DocumentData*> document) {
	if (const auto song = document->song()) {
		const auto title = song->title.trimmed();
		if (!title.isEmpty()) {
			return { title, song->performer.trimmed() };
		}
	}
	auto name = document->filename();
	const auto dot = name.lastIndexOf('.');
	if (dot > 0) {
		name = name.mid(0, dot);
	}
	const auto dash = name.indexOf(u" - "_q);
	if (dash > 0) {
		return { name.mid(dash + 3).trimmed(), name.mid(0, dash).trimmed() };
	}
	return { name.isEmpty() ? u"Unknown track"_q : name, QString() };
}

[[nodiscard]] Track MakeTrack(
		not_null<DocumentData*> document,
		FullMsgId context) {
	auto result = Track();
	result.context = context;
	result.document = document;
	const auto names = SongNames(document);
	result.title = names.first;
	result.performer = names.second;
	result.duration = document->duration();
	return result;
}

[[nodiscard]] Track TrackFromItem(not_null<HistoryItem*> item) {
	if (const auto media = item->media()) {
		if (const auto document = media->document()) {
			return MakeTrack(document, item->fullId());
		}
	}
	return Track();
}

[[nodiscard]] QString FormatMs(crl::time ms) {
	return Ui::FormatDurationText(std::max(ms, crl::time(0)) / 1000);
}

[[nodiscard]] std::vector<LyricLine> ParseLrc(const QString &text) {
	static const auto time = QRegularExpression(
		u"\\[(\\d+):(\\d+(?:[.:]\\d+)?)\\]"_q);
	auto result = std::vector<LyricLine>();
	for (const auto &raw : text.split('\n')) {
		auto matches = time.globalMatch(raw);
		auto starts = std::vector<crl::time>();
		auto end = 0;
		while (matches.hasNext()) {
			const auto match = matches.next();
			const auto minutes = match.captured(1).toLongLong();
			auto seconds = match.captured(2);
			seconds.replace(':', '.');
			starts.push_back(crl::time(minutes * 60000
				+ std::llround(seconds.toDouble() * 1000.)));
			end = match.capturedEnd(0);
		}
		if (starts.empty()) {
			continue;
		}
		const auto line = raw.mid(end).trimmed();
		for (const auto start : starts) {
			result.push_back({ start, line });
		}
	}
	ranges::stable_sort(result, ranges::less(), &LyricLine::start);
	return result;
}

[[nodiscard]] std::vector<Row> Wrap(
		const QString &text,
		const QFontMetrics &metrics,
		int width) {
	auto rows = std::vector<Row>();
	auto current = QString();
	for (const auto &word : text.split(' ', Qt::SkipEmptyParts)) {
		const auto candidate = current.isEmpty()
			? word
			: (current + ' ' + word);
		if (!current.isEmpty()
			&& metrics.horizontalAdvance(candidate) > width) {
			rows.push_back({ current, metrics.horizontalAdvance(current) });
			current = word;
		} else {
			current = candidate;
		}
	}
	if (!current.isEmpty() || rows.empty()) {
		rows.push_back({ current, metrics.horizontalAdvance(current) });
	}
	return rows;
}

[[nodiscard]] QColor AverageColor(const QImage &image) {
	if (image.isNull()) {
		return QColor(120, 24, 48);
	}
	const auto small = image.convertToFormat(
		QImage::Format_ARGB32).scaled(
			1,
			1,
			Qt::IgnoreAspectRatio,
			Qt::SmoothTransformation);
	auto color = QColor(small.pixel(0, 0));
	auto h = 0.f;
	auto s = 0.f;
	auto v = 0.f;
	color.getHsvF(&h, &s, &v);
	if (h < 0.f) {
		h = 0.95f;
	}
	return QColor::fromHsvF(
		h,
		std::clamp(s * 1.2f + 0.25f, 0.35f, 0.85f),
		std::clamp(v * 0.6f, 0.22f, 0.42f));
}

// Icons.

QPen IconPen(QColor color, float64 width) {
	auto pen = QPen(color, width);
	pen.setCapStyle(Qt::RoundCap);
	pen.setJoinStyle(Qt::RoundJoin);
	return pen;
}

void PaintPlay(QPainter &p, QPointF c, float64 size, QColor color) {
	auto path = QPainterPath();
	const auto h = size * 0.5;
	path.moveTo(c.x() - h * 0.7, c.y() - h);
	path.lineTo(c.x() + h, c.y());
	path.lineTo(c.x() - h * 0.7, c.y() + h);
	path.closeSubpath();
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	p.drawPath(path);
}

void PaintPause(QPainter &p, QPointF c, float64 size, QColor color) {
	const auto h = size * 0.5;
	const auto w = size * 0.28;
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	p.drawRoundedRect(QRectF(c.x() - h * 0.75, c.y() - h, w, size), w / 3, w / 3);
	p.drawRoundedRect(QRectF(c.x() + h * 0.75 - w, c.y() - h, w, size), w / 3, w / 3);
}

void PaintSkip(
		QPainter &p,
		QPointF c,
		float64 size,
		QColor color,
		bool forward) {
	const auto h = size * 0.5;
	const auto dir = forward ? 1. : -1.;
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	for (const auto shift : { -h * 0.5, h * 0.5 }) {
		auto path = QPainterPath();
		const auto x = c.x() + shift * dir;
		path.moveTo(x - dir * h * 0.5, c.y() - h * 0.7);
		path.lineTo(x + dir * h * 0.5, c.y());
		path.lineTo(x - dir * h * 0.5, c.y() + h * 0.7);
		path.closeSubpath();
		p.drawPath(path);
	}
}

void PaintArrowHead(QPainter &p, QPointF tip, QPointF dir, float64 size) {
	const auto len = std::sqrt(dir.x() * dir.x() + dir.y() * dir.y());
	if (len <= 0.) {
		return;
	}
	const auto d = QPointF(dir.x() / len, dir.y() / len);
	const auto n = QPointF(-d.y(), d.x());
	p.drawLine(tip, tip - d * size + n * size * 0.8);
	p.drawLine(tip, tip - d * size - n * size * 0.8);
}

void PaintShuffle(QPainter &p, QPointF c, float64 size, QColor color) {
	const auto h = size * 0.5;
	p.setPen(IconPen(color, S(2)));
	p.setBrush(Qt::NoBrush);
	auto one = QPainterPath();
	one.moveTo(c.x() - h, c.y() - h * 0.6);
	one.cubicTo(
		c.x(), c.y() - h * 0.6,
		c.x(), c.y() + h * 0.6,
		c.x() + h, c.y() + h * 0.6);
	auto two = QPainterPath();
	two.moveTo(c.x() - h, c.y() + h * 0.6);
	two.cubicTo(
		c.x(), c.y() + h * 0.6,
		c.x(), c.y() - h * 0.6,
		c.x() + h, c.y() - h * 0.6);
	p.drawPath(one);
	p.drawPath(two);
	PaintArrowHead(p, QPointF(c.x() + h, c.y() + h * 0.6), QPointF(1, 0), h * 0.35);
	PaintArrowHead(p, QPointF(c.x() + h, c.y() - h * 0.6), QPointF(1, 0), h * 0.35);
}

void PaintRepeat(
		QPainter &p,
		QPointF c,
		float64 size,
		QColor color,
		bool one) {
	const auto h = size * 0.5;
	p.setPen(IconPen(color, S(2)));
	p.setBrush(Qt::NoBrush);
	const auto rect = QRectF(c.x() - h, c.y() - h * 0.55, size, h * 1.1);
	auto path = QPainterPath();
	path.addRoundedRect(rect, h * 0.4, h * 0.4);
	p.drawPath(path);
	PaintArrowHead(p, QPointF(c.x() + h * 0.2, rect.top()), QPointF(1, 0), h * 0.3);
	PaintArrowHead(p, QPointF(c.x() - h * 0.2, rect.bottom()), QPointF(-1, 0), h * 0.3);
	if (one) {
		p.setFont(Font(9, true));
		p.drawText(
			QRectF(c.x() - h, c.y() - h, size, size),
			Qt::AlignCenter,
			u"1"_q);
	}
}

void PaintHeart(
		QPainter &p,
		QPointF c,
		float64 size,
		QColor color,
		bool filled) {
	const auto h = size * 0.5;
	auto path = QPainterPath();
	path.moveTo(c.x(), c.y() + h * 0.85);
	path.cubicTo(
		c.x() - h * 1.4, c.y() - h * 0.1,
		c.x() - h * 0.6, c.y() - h * 1.15,
		c.x(), c.y() - h * 0.45);
	path.cubicTo(
		c.x() + h * 0.6, c.y() - h * 1.15,
		c.x() + h * 1.4, c.y() - h * 0.1,
		c.x(), c.y() + h * 0.85);
	if (filled) {
		p.setPen(Qt::NoPen);
		p.setBrush(color);
	} else {
		p.setPen(IconPen(color, S(2)));
		p.setBrush(Qt::NoBrush);
	}
	p.drawPath(path);
}

void PaintQueueIcon(QPainter &p, QPointF c, float64 size, QColor color) {
	const auto h = size * 0.5;
	p.setPen(IconPen(color, S(2)));
	p.setBrush(Qt::NoBrush);
	for (auto i = 0; i != 3; ++i) {
		const auto y = c.y() - h * 0.6 + i * h * 0.6;
		p.drawLine(QPointF(c.x() - h, y), QPointF(c.x() + (i == 2 ? 0. : h), y));
	}
	PaintPlay(p, QPointF(c.x() + h * 0.6, c.y() + h * 0.6), h * 0.8, color);
}

void PaintVolumeIcon(
		QPainter &p,
		QPointF c,
		float64 size,
		QColor color,
		float64 volume) {
	const auto h = size * 0.5;
	auto path = QPainterPath();
	path.moveTo(c.x() - h, c.y() - h * 0.35);
	path.lineTo(c.x() - h * 0.45, c.y() - h * 0.35);
	path.lineTo(c.x() + h * 0.1, c.y() - h * 0.85);
	path.lineTo(c.x() + h * 0.1, c.y() + h * 0.85);
	path.lineTo(c.x() - h * 0.45, c.y() + h * 0.35);
	path.lineTo(c.x() - h, c.y() + h * 0.35);
	path.closeSubpath();
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	p.drawPath(path);
	p.setPen(IconPen(color, S(2)));
	p.setBrush(Qt::NoBrush);
	if (volume <= 0.) {
		p.drawLine(
			QPointF(c.x() + h * 0.4, c.y() - h * 0.35),
			QPointF(c.x() + h, c.y() + h * 0.35));
		p.drawLine(
			QPointF(c.x() + h, c.y() - h * 0.35),
			QPointF(c.x() + h * 0.4, c.y() + h * 0.35));
		return;
	}
	const auto arcs = (volume > 0.5) ? 2 : 1;
	for (auto i = 0; i != arcs; ++i) {
		const auto r = h * (0.45 + 0.4 * i);
		p.drawArc(
			QRectF(c.x() + h * 0.1 - r, c.y() - r, r * 2, r * 2),
			-50 * 16,
			100 * 16);
	}
}

void PaintChevronDown(QPainter &p, QPointF c, float64 size, QColor color) {
	const auto h = size * 0.5;
	p.setPen(IconPen(color, S(2)));
	p.setBrush(Qt::NoBrush);
	p.drawLine(QPointF(c.x() - h * 0.7, c.y() - h * 0.3), QPointF(c.x(), c.y() + h * 0.35));
	p.drawLine(QPointF(c.x(), c.y() + h * 0.35), QPointF(c.x() + h * 0.7, c.y() - h * 0.3));
}

void PaintSearchIcon(QPainter &p, QPointF c, float64 size, QColor color) {
	const auto h = size * 0.5;
	p.setPen(IconPen(color, S(2)));
	p.setBrush(Qt::NoBrush);
	p.drawEllipse(QPointF(c.x() - h * 0.15, c.y() - h * 0.15), h * 0.6, h * 0.6);
	p.drawLine(QPointF(c.x() + h * 0.3, c.y() + h * 0.3), QPointF(c.x() + h * 0.85, c.y() + h * 0.85));
}

void PaintEqualizer(
		QPainter &p,
		QRectF rect,
		QColor color,
		crl::time now,
		bool animated) {
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	const auto bars = 4;
	const auto gap = rect.width() / (bars * 3 - 1);
	const auto width = gap * 2;
	for (auto i = 0; i != bars; ++i) {
		const auto phase = animated
			? (0.5 + 0.5 * std::sin(now / 160. + i * 1.7))
			: (0.3 + 0.15 * i);
		const auto height = rect.height() * (0.25 + 0.75 * phase);
		p.drawRoundedRect(
			QRectF(
				rect.x() + i * (width + gap),
				rect.bottom() - height,
				width,
				height),
			width / 2,
			width / 2);
	}
}

void PaintNote(QPainter &p, QPointF c, float64 size, QColor color) {
	const auto h = size * 0.5;
	p.setPen(IconPen(color, S(3)));
	p.setBrush(Qt::NoBrush);
	p.drawLine(QPointF(c.x() + h * 0.2, c.y() + h * 0.5), QPointF(c.x() + h * 0.2, c.y() - h * 0.7));
	p.drawLine(QPointF(c.x() + h * 0.2, c.y() - h * 0.7), QPointF(c.x() + h * 0.7, c.y() - h * 0.45));
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	p.drawEllipse(QPointF(c.x() - h * 0.1, c.y() + h * 0.5), h * 0.32, h * 0.26);
}

void PaintCover(
		QPainter &p,
		QRectF rect,
		const QImage &image,
		float64 radius) {
	auto path = QPainterPath();
	path.addRoundedRect(rect, radius, radius);
	p.save();
	p.setClipPath(path);
	if (image.isNull()) {
		auto gradient = QLinearGradient(rect.topLeft(), rect.bottomRight());
		gradient.setColorAt(0., QColor(92, 38, 70));
		gradient.setColorAt(1., QColor(38, 30, 64));
		p.fillRect(rect, gradient);
		PaintNote(p, rect.center(), rect.width() * 0.4, White(160));
	} else {
		const auto side = std::min(image.width(), image.height());
		const auto source = QRect(
			(image.width() - side) / 2,
			(image.height() - side) / 2,
			side,
			side);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		p.drawImage(rect, image, source);
	}
	p.restore();
}

// Liked tracks storage.

[[nodiscard]] QString StoragePath() {
	return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
		+ u"/deltagram_music.ini"_q;
}

[[nodiscard]] base::flat_map<DocumentId, FullMsgId> &Liked() {
	static auto result = [] {
		auto map = base::flat_map<DocumentId, FullMsgId>();
		auto settings = QSettings(StoragePath(), QSettings::IniFormat);
		for (const auto &entry : settings.value(u"liked"_q).toStringList()) {
			const auto parts = entry.split(':');
			if (parts.size() != 3) {
				continue;
			}
			const auto document = DocumentId(parts[0].toULongLong());
			const auto peer = DeserializePeerId(parts[1].toULongLong());
			const auto msg = MsgId(parts[2].toLongLong());
			if (document) {
				map.emplace(document, FullMsgId(peer, msg));
			}
		}
		return map;
	}();
	return result;
}

void SaveLiked() {
	auto list = QStringList();
	for (const auto &[document, context] : Liked()) {
		list.push_back(QString::number(document)
			+ ':'
			+ QString::number(SerializePeerId(context.peer))
			+ ':'
			+ QString::number(context.msg.bare));
	}
	auto settings = QSettings(StoragePath(), QSettings::IniFormat);
	settings.setValue(u"liked"_q, list);
}

[[nodiscard]] base::flat_map<DocumentId, Lyrics> &LyricsCache() {
	static auto result = base::flat_map<DocumentId, Lyrics>();
	return result;
}

class FullPlayer final : public Ui::RpWidget {
public:
	FullPlayer(
		QWidget *parent,
		not_null<Window::SessionController*> controller);

	void showAnimated();

protected:
	void paintEvent(QPaintEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void wheelEvent(QWheelEvent *e) override;
	void keyPressEvent(QKeyEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	struct Hit {
		QRect rect;
		Fn<void()> action;
	};

	bool tick(crl::time now);
	void refreshTrack();
	void refreshQueue();
	void requestLyrics(const Track &track);
	void searchLyrics(uint64 requestId, const Track &track);
	bool applyLyrics(DocumentId document, const QJsonObject &object);
	void send(QUrl url, Fn<void(QByteArray, int)> done);

	[[nodiscard]] QImage cover(const Track &track);
	[[nodiscard]] bool liked(const Track &track) const;
	void toggleLike(const Track &track);
	void play(const Track &track);
	void notice(const QString &text);
	void close();

	[[nodiscard]] crl::time position() const;
	[[nodiscard]] crl::time length() const;
	[[nodiscard]] bool playing() const;

	void addHit(QRect rect, Fn<void()> action);
	void paintBackground(QPainter &p);
	void paintTabs(QPainter &p);
	void paintPanel(QPainter &p);
	void paintWave(QPainter &p, QRect rect);
	void paintNowPlaying(QPainter &p, QRect rect);
	void paintLyrics(QPainter &p, QRect rect);
	void paintHome(QPainter &p, QRect rect);
	void paintSearch(QPainter &p, QRect rect);
	void paintLibrary(QPainter &p, QRect rect);
	void paintPlaylists(QPainter &p, QRect rect);
	void paintQueue(QPainter &p, QRect rect);
	int paintTrackList(
		QPainter &p,
		QRect rect,
		int top,
		const std::vector<Track> &tracks);
	int paintGrid(
		QPainter &p,
		QRect rect,
		int top,
		const std::vector<Track> &tracks);
	int paintHeader(QPainter &p, QRect rect, int top, const QString &text);
	int paintConnectCard(
		QPainter &p,
		QRect rect,
		int top,
		const QString &subtitle);
	void paintNotice(QPainter &p);

	[[nodiscard]] std::vector<Track> likedTracks() const;
	[[nodiscard]] std::vector<Track> searchResults() const;

	const not_null<Window::SessionController*> _controller;
	const not_null<QNetworkAccessManager*> _network;
	Ui::Animations::Basic _ticker;

	Tab _tab = Tab::NowPlaying;
	Track _track;
	std::vector<Track> _queue;
	int _queueCurrent = -1;

	struct Cover {
		std::shared_ptr<Data::DocumentMedia> media;
		QImage image;
	};
	base::flat_map<DocumentId, Cover> _covers;
	QColor _tint = QColor(120, 24, 48);
	DocumentId _tintFor = 0;

	uint64 _lyricsRequest = 0;
	float64 _lyricsOffset = 0.;
	bool _lyricsOffsetValid = false;
	int _plainScroll = 0;

	base::flat_map<Tab, int> _scroll;
	int _contentHeight = 0;

	std::vector<Hit> _hits;
	QRect _hover;
	QPoint _mouse;
	QRect _progressRect;
	QRect _volumeRect;
	bool _seeking = false;
	float64 _seekProgress = 0.;
	bool _volumeDragging = false;

	QString _query;
	bool _searchSoundCloud = false;
	bool _searchAlbums = false;

	QString _notice;
	base::Timer _noticeTimer;
	crl::time _now = 0;

};

QPointer<FullPlayer> &Current() {
	static auto result = QPointer<FullPlayer>();
	return result;
}

FullPlayer::FullPlayer(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: RpWidget(parent)
, _controller(controller)
, _network(new QNetworkAccessManager(this))
, _noticeTimer([=] { _notice = QString(); update(); }) {
	setMouseTracking(true);
	setFocusPolicy(Qt::StrongFocus);
	setAttribute(Qt::WA_OpaquePaintEvent);

	_ticker.init([=](crl::time now) { return tick(now); });

	instance()->updatedNotifier(
	) | rpl::on_next([=](const TrackState &state) {
		if (state.id.type() == kSong) {
			if (state.id.audio() != _track.document
				|| state.id.contextId() != _track.context) {
				refreshTrack();
			}
		}
	}, lifetime());

	instance()->trackChanged(
	) | rpl::on_next([=](AudioMsgId::Type type) {
		if (type == kSong) {
			refreshTrack();
		}
	}, lifetime());

	instance()->playlistChanges(
		kSong
	) | rpl::on_next([=] {
		refreshQueue();
		update();
	}, lifetime());

	controller->session().downloaderTaskFinished(
	) | rpl::on_next([=] {
		update();
	}, lifetime());

	refreshTrack();
}

void FullPlayer::showAnimated() {
	show();
	raise();
	setFocus();
	if (!_ticker.animating()) {
		_ticker.start();
	}
	update();
}

bool FullPlayer::tick(crl::time now) {
	_now = now;
	if (!isVisible()) {
		return false;
	}
	update();
	return true;
}

void FullPlayer::refreshTrack() {
	const auto current = instance()->current(kSong);
	const auto document = current.audio();
	const auto previous = _track.document;
	_track = document
		? MakeTrack(document, current.contextId())
		: Track();
	if (_track && !_track.duration) {
		_track.duration = length();
	}
	refreshQueue();
	if (_track.document != previous) {
		_lyricsOffsetValid = false;
		_plainScroll = 0;
		if (_track) {
			requestLyrics(_track);
		}
	}
	update();
}

void FullPlayer::refreshQueue() {
	auto index = -1;
	const auto items = instance()->playlistItems(kSong, &index);
	_queue.clear();
	_queueCurrent = -1;
	for (auto i = 0, count = int(items.size()); i != count; ++i) {
		if (auto track = TrackFromItem(items[i])) {
			if (i == index) {
				_queueCurrent = int(_queue.size());
			}
			_queue.push_back(std::move(track));
		}
	}
	if (_queueCurrent < 0 && _track) {
		for (auto i = 0, count = int(_queue.size()); i != count; ++i) {
			if (_queue[i].context == _track.context) {
				_queueCurrent = i;
				break;
			}
		}
	}
}

void FullPlayer::send(QUrl url, Fn<void(QByteArray, int)> done) {
	auto request = QNetworkRequest(url);
	request.setHeader(
		QNetworkRequest::UserAgentHeader,
		u"DeltaGram Desktop"_q);
	const auto reply = _network->get(request);
	QObject::connect(reply, &QNetworkReply::finished, this, [=] {
		reply->deleteLater();
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		done(
			(reply->error() == QNetworkReply::NoError
				? reply->readAll()
				: QByteArray()),
			status);
	});
}

void FullPlayer::requestLyrics(const Track &track) {
	const auto id = track.document->id;
	auto &cached = LyricsCache()[id];
	if (cached.state == Lyrics::State::Synced
		|| cached.state == Lyrics::State::Plain) {
		return;
	}
	cached = Lyrics{ Lyrics::State::Loading };
	const auto requestId = ++_lyricsRequest;
	if (track.performer.isEmpty()) {
		searchLyrics(requestId, track);
		return;
	}
	auto query = QUrlQuery();
	query.addQueryItem(u"track_name"_q, track.title);
	query.addQueryItem(u"artist_name"_q, track.performer);
	if (track.duration > 0) {
		query.addQueryItem(
			u"duration"_q,
			QString::number(track.duration / 1000));
	}
	auto url = QUrl(u"https://lrclib.net/api/get"_q);
	url.setQuery(query);
	const auto copy = track;
	send(url, [=](QByteArray data, int status) {
		const auto document = QJsonDocument::fromJson(data);
		if (status == 200
			&& document.isObject()
			&& applyLyrics(id, document.object())) {
			update();
			return;
		}
		searchLyrics(requestId, copy);
	});
}

void FullPlayer::searchLyrics(uint64 requestId, const Track &track) {
	const auto id = track.document->id;
	auto query = QUrlQuery();
	query.addQueryItem(
		u"q"_q,
		(track.performer.isEmpty()
			? track.title
			: (track.performer + ' ' + track.title)));
	auto url = QUrl(u"https://lrclib.net/api/search"_q);
	url.setQuery(query);
	send(url, [=](QByteArray data, int status) {
		const auto document = QJsonDocument::fromJson(data);
		if (status == 200 && document.isArray()) {
			const auto list = document.array();
			for (const auto &entry : list) {
				const auto object = entry.toObject();
				if (!object.value(u"syncedLyrics"_q).toString().isEmpty()
					&& applyLyrics(id, object)) {
					update();
					return;
				}
			}
			for (const auto &entry : list) {
				if (applyLyrics(id, entry.toObject())) {
					update();
					return;
				}
			}
		}
		LyricsCache()[id] = Lyrics{ Lyrics::State::NotFound };
		update();
	});
}

bool FullPlayer::applyLyrics(DocumentId document, const QJsonObject &object) {
	auto result = Lyrics();
	const auto synced = object.value(u"syncedLyrics"_q).toString();
	if (!synced.isEmpty()) {
		result.lines = ParseLrc(synced);
		if (!result.lines.empty()) {
			result.state = Lyrics::State::Synced;
		}
	}
	if (result.state == Lyrics::State::None) {
		const auto plain = object.value(u"plainLyrics"_q).toString();
		if (plain.trimmed().isEmpty()) {
			return false;
		}
		for (const auto &line : plain.split('\n')) {
			result.lines.push_back({ 0, line.trimmed() });
		}
		result.state = Lyrics::State::Plain;
	}
	LyricsCache()[document] = std::move(result);
	return true;
}

QImage FullPlayer::cover(const Track &track) {
	if (!track.document) {
		return QImage();
	}
	auto &entry = _covers[track.document->id];
	if (!entry.image.isNull()) {
		return entry.image;
	}
	if (!track.document->hasThumbnail()) {
		return QImage();
	}
	if (!entry.media) {
		entry.media = track.document->createMediaView();
		entry.media->thumbnailWanted(Data::FileOrigin(track.context));
	}
	if (const auto image = entry.media->thumbnail()) {
		entry.image = image->original();
	}
	return entry.image;
}

bool FullPlayer::liked(const Track &track) const {
	return track.document && Liked().contains(track.document->id);
}

void FullPlayer::toggleLike(const Track &track) {
	if (!track.document) {
		return;
	}
	auto &map = Liked();
	const auto id = track.document->id;
	if (map.contains(id)) {
		map.remove(id);
	} else {
		map.emplace(id, track.context);
	}
	SaveLiked();
	update();
}

void FullPlayer::play(const Track &track) {
	if (!track.document) {
		return;
	}
	if (_track.document == track.document
		&& _track.context == track.context) {
		instance()->playPause(kSong);
	} else {
		instance()->play(AudioMsgId(track.document, track.context));
	}
	update();
}

void FullPlayer::notice(const QString &text) {
	_notice = text;
	_noticeTimer.callOnce(2500);
	update();
}

void FullPlayer::close() {
	hide();
	_ticker.stop();
	deleteLater();
}

crl::time FullPlayer::position() const {
	const auto state = instance()->getState(kSong);
	if (!state.frequency || state.id.audio() != _track.document) {
		return 0;
	}
	if (Media::Player::IsStoppedOrStopping(state.state)) {
		return 0;
	}
	return (state.position * 1000) / state.frequency;
}

crl::time FullPlayer::length() const {
	const auto state = instance()->getState(kSong);
	if (state.frequency && state.length && state.id.audio()) {
		return (state.length * 1000) / state.frequency;
	}
	return _track.document ? _track.document->duration() : 0;
}

bool FullPlayer::playing() const {
	const auto state = instance()->getState(kSong);
	return state.id.audio()
		&& (Media::Player::ShowPauseIcon(state.state)
			|| instance()->isSeeking(kSong));
}

void FullPlayer::addHit(QRect rect, Fn<void()> action) {
	_hits.push_back({ rect, std::move(action) });
}

std::vector<Track> FullPlayer::likedTracks() const {
	auto result = std::vector<Track>();
	auto &owner = _controller->session().data();
	for (const auto &[id, context] : Liked()) {
		if (const auto item = owner.message(context)) {
			if (auto track = TrackFromItem(item)) {
				result.push_back(std::move(track));
			}
		}
	}
	return result;
}

std::vector<Track> FullPlayer::searchResults() const {
	auto result = std::vector<Track>();
	const auto query = _query.trimmed();
	if (query.isEmpty()) {
		return result;
	}
	auto seen = base::flat_set<DocumentId>();
	const auto check = [&](const Track &track) {
		if (seen.contains(track.document->id)) {
			return;
		}
		if (track.title.contains(query, Qt::CaseInsensitive)
			|| track.performer.contains(query, Qt::CaseInsensitive)) {
			seen.emplace(track.document->id);
			result.push_back(track);
		}
	};
	for (const auto &track : _queue) {
		check(track);
	}
	for (const auto &track : likedTracks()) {
		check(track);
	}
	return result;
}

void FullPlayer::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.setRenderHint(QPainter::TextAntialiasing);
	_hits.clear();

	paintBackground(p);

	const auto top = S(76);
	const auto bottom = height() - S(16) - S(108) - S(12);
	const auto content = QRect(0, top, width(), std::max(bottom - top, 0));
	p.save();
	p.setClipRect(content);
	switch (_tab) {
	case Tab::NowPlaying: paintNowPlaying(p, content); break;
	case Tab::Home: paintHome(p, content); break;
	case Tab::Search: paintSearch(p, content); break;
	case Tab::Library: paintLibrary(p, content); break;
	case Tab::Playlists: paintPlaylists(p, content); break;
	case Tab::Queue: paintQueue(p, content); break;
	}
	p.restore();

	paintTabs(p);
	paintPanel(p);
	paintNotice(p);
}

void FullPlayer::paintBackground(QPainter &p) {
	if (_tab != Tab::NowPlaying) {
		p.fillRect(rect(), QColor(22, 22, 26));
		return;
	}
	const auto id = _track.document ? _track.document->id : DocumentId(0);
	if (_tintFor != id || id == 0) {
		const auto image = cover(_track);
		if (!image.isNull() || id == 0) {
			_tint = AverageColor(image);
			_tintFor = id;
		}
	}
	auto gradient = QLinearGradient(0, 0, width() * 0.35, height());
	gradient.setColorAt(0., _tint);
	gradient.setColorAt(0.55, _tint.darker(220));
	gradient.setColorAt(1., QColor(14, 12, 16));
	p.fillRect(rect(), gradient);
}

void FullPlayer::paintTabs(QPainter &p) {
	const auto tabs = {
		Tab::NowPlaying,
		Tab::Home,
		Tab::Search,
		Tab::Library,
		Tab::Playlists,
		Tab::Queue,
	};
	const auto font = Font(14, true);
	const auto metrics = QFontMetrics(font);
	const auto height = S(38);
	const auto padding = S(18);
	auto total = S(6);
	for (const auto tab : tabs) {
		total += metrics.horizontalAdvance(TabName(tab)) + padding * 2;
	}
	total += S(6);
	const auto bar = QRect((width() - total) / 2, S(20), total, height + S(8));
	p.setPen(Qt::NoPen);
	p.setBrush(White(22));
	p.drawRoundedRect(bar, bar.height() / 2., bar.height() / 2.);

	p.setFont(font);
	auto x = bar.x() + S(4);
	for (const auto tab : tabs) {
		const auto w = metrics.horizontalAdvance(TabName(tab)) + padding * 2;
		const auto pill = QRect(x, bar.y() + S(4), w, height);
		const auto active = (_tab == tab);
		if (active) {
			p.setPen(Qt::NoPen);
			p.setBrush((tab == Tab::NowPlaying) ? Accent() : Blue());
			p.drawRoundedRect(pill, height / 2., height / 2.);
		} else if (_hover == pill) {
			p.setPen(Qt::NoPen);
			p.setBrush(White(18));
			p.drawRoundedRect(pill, height / 2., height / 2.);
		}
		p.setPen(active ? White() : White(190));
		p.drawText(pill, Qt::AlignCenter, TabName(tab));
		addHit(pill, [=] {
			_tab = tab;
			update();
		});
		x += w;
	}

	// Equalizer on the left, collapse on the right.
	PaintEqualizer(
		p,
		QRectF(S(28), S(30), S(22), S(22)),
		(_tab == Tab::NowPlaying) ? Accent() : Blue(),
		_now,
		playing());
	const auto collapse = QRect(width() - S(64), S(20), S(44), S(44));
	if (_hover == collapse) {
		p.setPen(Qt::NoPen);
		p.setBrush(White(22));
		p.drawEllipse(collapse);
	}
	PaintChevronDown(p, QRectF(collapse).center(), S(22), White());
	addHit(collapse, [=] { close(); });
}

void FullPlayer::paintWave(QPainter &p, QRect rect) {
	const auto total = length();
	const auto progress = _seeking
		? _seekProgress
		: (total > 0 ? std::clamp(position() / float64(total), 0., 1.) : 0.);
	const auto midY = rect.center().y() + 0.5;
	const auto split = rect.x() + rect.width() * progress;

	// Rest: straight thin line.
	p.setPen(IconPen(White(70), S(2)));
	p.drawLine(QPointF(split, midY), QPointF(rect.right(), midY));

	// Played: sine wave.
	if (split > rect.x() + 1) {
		const auto amplitude = playing() ? S(3) : S(1);
		const auto wavelength = float64(S(20));
		const auto phase = playing() ? (_now / 180.) : 0.;
		auto path = QPainterPath();
		path.moveTo(rect.x(), midY);
		for (auto x = float64(rect.x()); x <= split; x += 1.) {
			const auto y = midY + amplitude * std::sin(
				(x - rect.x()) / wavelength * 2. * kPi - phase);
			path.lineTo(x, y);
		}
		p.setPen(IconPen(Accent(), S(3)));
		p.setBrush(Qt::NoBrush);
		p.drawPath(path);
	}

	// Knob.
	p.setPen(Qt::NoPen);
	p.setBrush(White());
	p.drawRoundedRect(
		QRectF(split - S(2), midY - S(8), S(4), S(16)),
		S(2),
		S(2));

	_progressRect = rect.adjusted(0, -S(8), 0, S(8));
}

void FullPlayer::paintPanel(QPainter &p) {
	const auto panel = QRect(
		S(16),
		height() - S(16) - S(108),
		width() - S(32),
		S(108));
	p.setPen(Qt::NoPen);
	p.setBrush((_tab == Tab::NowPlaying) ? QColor(0, 0, 0, 90) : QColor(36, 36, 42));
	p.drawRoundedRect(panel, S(22), S(22));

	const auto nowPlaying = (_tab == Tab::NowPlaying);
	const auto has = bool(_track);

	// Left: cover + names.
	auto left = panel.x() + S(20);
	if (!nowPlaying && has) {
		const auto coverRect = QRect(left, panel.center().y() - S(30), S(60), S(60));
		PaintCover(p, coverRect, cover(_track), S(10));
		addHit(coverRect, [=] { _tab = Tab::NowPlaying; update(); });
		left += S(76);
	}
	const auto namesWidth = std::max(panel.width() / 4 - S(40), S(80));
	if (has) {
		p.setPen(White());
		p.setFont(Font(15, true));
		const auto titleMetrics = QFontMetrics(p.font());
		p.drawText(
			QRect(left, panel.center().y() - S(22), namesWidth, S(22)),
			Qt::AlignLeft | Qt::AlignVCenter,
			titleMetrics.elidedText(_track.title, Qt::ElideRight, namesWidth));
		p.setPen(White(150));
		p.setFont(Font(13));
		const auto performerMetrics = QFontMetrics(p.font());
		p.drawText(
			QRect(left, panel.center().y() + S(2), namesWidth, S(20)),
			Qt::AlignLeft | Qt::AlignVCenter,
			performerMetrics.elidedText(
				_track.performer.isEmpty() ? u"Unknown artist"_q : _track.performer,
				Qt::ElideRight,
				namesWidth));
	} else {
		p.setPen(White(150));
		p.setFont(Font(14));
		p.drawText(
			QRect(left, panel.y(), namesWidth + S(80), panel.height()),
			Qt::AlignLeft | Qt::AlignVCenter,
			u"Ничего не играет"_q);
	}

	// Center: controls + wave.
	const auto centerX = panel.center().x();
	const auto buttonsY = panel.y() + S(36);
	const auto accent = nowPlaying ? Accent() : Blue();
	const auto shuffle = (Core::App().settings().playerOrderMode()
		== Media::OrderMode::Shuffle);
	const auto repeat = Core::App().settings().playerRepeatMode();

	const auto button = [&](int dx, int size, auto &&paint, Fn<void()> action) {
		const auto r = QRect(centerX + dx - size / 2, buttonsY - size / 2, size, size);
		if (_hover == r) {
			p.setPen(Qt::NoPen);
			p.setBrush(White(20));
			p.drawEllipse(r);
		}
		paint(QPointF(QRectF(r).center()));
		addHit(r, std::move(action));
	};
	button(-S(120), S(36), [&](QPointF c) {
		PaintShuffle(p, c, S(18), shuffle ? accent : White(200));
	}, [=] {
		auto &settings = Core::App().settings();
		settings.setPlayerOrderMode(
			(settings.playerOrderMode() == Media::OrderMode::Shuffle)
				? Media::OrderMode::Default
				: Media::OrderMode::Shuffle);
		Core::App().saveSettingsDelayed();
		update();
	});
	button(-S(62), S(40), [&](QPointF c) {
		PaintSkip(p, c, S(18), White(), false);
	}, [=] { instance()->previous(kSong); });
	{
		const auto size = S(48);
		const auto r = QRect(centerX - size / 2, buttonsY - size / 2, size, size);
		p.setPen(Qt::NoPen);
		p.setBrush((_hover == r) ? White(235) : White());
		p.drawEllipse(r);
		if (playing()) {
			PaintPause(p, QRectF(r).center(), S(18), QColor(20, 20, 24));
		} else {
			PaintPlay(p, QRectF(r).center() + QPointF(S(2), 0), S(18), QColor(20, 20, 24));
		}
		addHit(r, [=] {
			if (_track) {
				instance()->playPause(kSong);
			} else {
				notice(u"Включите любой трек в чате"_q);
			}
		});
	}
	button(S(62), S(40), [&](QPointF c) {
		PaintSkip(p, c, S(18), White(), true);
	}, [=] { instance()->next(kSong); });
	button(S(120), S(36), [&](QPointF c) {
		PaintRepeat(
			p,
			c,
			S(18),
			(repeat != Media::RepeatMode::None) ? accent : White(200),
			repeat == Media::RepeatMode::One);
	}, [=] {
		auto &settings = Core::App().settings();
		settings.setPlayerRepeatMode([&] {
			switch (settings.playerRepeatMode()) {
			case Media::RepeatMode::None: return Media::RepeatMode::All;
			case Media::RepeatMode::All: return Media::RepeatMode::One;
			case Media::RepeatMode::One: return Media::RepeatMode::None;
			}
			return Media::RepeatMode::None;
		}());
		Core::App().saveSettingsDelayed();
		update();
	});

	const auto waveWidth = std::min(S(560), int(panel.width() * 0.42));
	const auto waveY = panel.y() + S(78);
	const auto waveRect = QRect(centerX - waveWidth / 2, waveY - S(5), waveWidth, S(10));
	const auto total = length();
	const auto shown = _seeking ? crl::time(_seekProgress * total) : position();
	p.setFont(Font(12));
	p.setPen(White(170));
	p.drawText(
		QRect(waveRect.x() - S(60), waveY - S(10), S(50), S(20)),
		Qt::AlignRight | Qt::AlignVCenter,
		FormatMs(shown));
	p.drawText(
		QRect(waveRect.right() + S(10), waveY - S(10), S(50), S(20)),
		Qt::AlignLeft | Qt::AlignVCenter,
		FormatMs(total));
	if (has) {
		paintWave(p, waveRect);
	} else {
		p.setPen(IconPen(White(70), S(2)));
		p.drawLine(waveRect.left(), waveY, waveRect.right(), waveY);
		_progressRect = QRect();
	}

	// Right: queue, like, volume.
	auto right = panel.right() - S(24);
	const auto iconButton = [&](int size, auto &&paint, Fn<void()> action) {
		const auto r = QRect(right - size, panel.center().y() - size / 2, size, size);
		if (_hover == r) {
			p.setPen(Qt::NoPen);
			p.setBrush(White(20));
			p.drawEllipse(r);
		}
		paint(QPointF(QRectF(r).center()));
		addHit(r, std::move(action));
		right -= size + S(8);
	};
	iconButton(S(40), [&](QPointF c) {
		PaintQueueIcon(p, c, S(18), (_tab == Tab::Queue) ? Blue() : White(220));
	}, [=] {
		_tab = (_tab == Tab::Queue) ? Tab::NowPlaying : Tab::Queue;
		update();
	});
	iconButton(S(40), [&](QPointF c) {
		const auto on = liked(_track);
		PaintHeart(p, c, S(18), on ? Accent() : White(220), on);
	}, [=] { toggleLike(_track); });

	const auto volume = Core::App().settings().songVolume();
	const auto sliderWidth = S(110);
	const auto slider = QRect(right - sliderWidth, panel.center().y() - S(2), sliderWidth, S(4));
	p.setPen(Qt::NoPen);
	p.setBrush(White(60));
	p.drawRoundedRect(slider, S(2), S(2));
	p.setBrush(accent);
	p.drawRoundedRect(
		QRect(slider.x(), slider.y(), int(slider.width() * volume), slider.height()),
		S(2),
		S(2));
	p.setBrush(White());
	p.drawEllipse(
		QPointF(slider.x() + slider.width() * volume, slider.center().y() + 0.5),
		S(6),
		S(6));
	_volumeRect = slider.adjusted(-S(6), -S(10), S(6), S(10));
	right -= sliderWidth + S(10);
	iconButton(S(36), [&](QPointF c) {
		PaintVolumeIcon(p, c, S(18), White(220), volume);
	}, [=] {
		auto &settings = Core::App().settings();
		const auto now = settings.songVolume();
		const auto value = (now > 0.)
			? 0.
			: std::max(settings.rememberedSongVolume(), 0.1);
		if (now > 0.) {
			settings.setRememberedSongVolume(now);
		}
		Media::Player::mixer()->setSongVolume(value);
		settings.setSongVolume(value);
		Core::App().saveSettingsDelayed();
		update();
	});
}

void FullPlayer::paintNowPlaying(QPainter &p, QRect rect) {
	if (!_track) {
		p.setPen(White(170));
		p.setFont(Font(20, true));
		p.drawText(
			rect,
			Qt::AlignCenter,
			u"Ничего не играет\nВключите любой трек в чате"_q);
		return;
	}
	const auto margin = S(64);
	const auto side = std::min({
		rect.height() - S(48),
		int(rect.width() * 0.38),
		S(460) });
	const auto coverRect = QRect(
		margin,
		rect.y() + (rect.height() - side) / 2,
		side,
		side);
	PaintCover(p, coverRect, cover(_track), S(18));

	// Names over the cover bottom.
	{
		auto path = QPainterPath();
		path.addRoundedRect(coverRect, S(18), S(18));
		p.save();
		p.setClipPath(path);
		auto shade = QLinearGradient(
			0,
			coverRect.bottom() - side * 0.4,
			0,
			coverRect.bottom());
		shade.setColorAt(0., QColor(0, 0, 0, 0));
		shade.setColorAt(1., QColor(0, 0, 0, 170));
		p.fillRect(coverRect, shade);
		p.restore();

		const auto inner = coverRect.width() - S(40);
		p.setPen(White());
		p.setFont(Font(24, true));
		p.drawText(
			QRect(coverRect.x() + S(20), coverRect.bottom() - S(84), inner, S(34)),
			Qt::AlignLeft | Qt::AlignVCenter,
			QFontMetrics(p.font()).elidedText(_track.title, Qt::ElideRight, inner));
		p.setPen(White(190));
		p.setFont(Font(16));
		p.drawText(
			QRect(coverRect.x() + S(20), coverRect.bottom() - S(48), inner, S(26)),
			Qt::AlignLeft | Qt::AlignVCenter,
			QFontMetrics(p.font()).elidedText(
				_track.performer.isEmpty() ? u"Unknown artist"_q : _track.performer,
				Qt::ElideRight,
				inner));
	}

	const auto lyrics = QRect(
		coverRect.right() + S(72),
		rect.y(),
		rect.right() - coverRect.right() - S(72) - margin,
		rect.height());
	if (lyrics.width() > S(120)) {
		paintLyrics(p, lyrics);
	}
}

void FullPlayer::paintLyrics(QPainter &p, QRect rect) {
	const auto i = LyricsCache().find(_track.document->id);
	const auto state = (i != LyricsCache().end())
		? i->second.state
		: Lyrics::State::None;
	if (state == Lyrics::State::None || state == Lyrics::State::Loading) {
		p.setPen(White(150));
		p.setFont(Font(22, true));
		p.drawText(rect, Qt::AlignLeft | Qt::AlignVCenter, u"Загрузка текста…"_q);
		return;
	} else if (state == Lyrics::State::NotFound) {
		p.setPen(White(150));
		p.setFont(Font(22, true));
		p.drawText(rect, Qt::AlignLeft | Qt::AlignVCenter, u"Текст песни не найден"_q);
		return;
	}
	const auto &lines = i->second.lines;
	const auto synced = (state == Lyrics::State::Synced);
	const auto font = Font(synced ? 36 : 24, true);
	const auto metrics = QFontMetrics(font);
	const auto lineHeight = metrics.height();
	const auto gap = synced ? S(22) : S(10);
	p.setFont(font);

	// Layout.
	auto layouts = std::vector<std::vector<Row>>();
	auto heights = std::vector<int>();
	layouts.reserve(lines.size());
	for (const auto &line : lines) {
		layouts.push_back(Wrap(
			line.text.isEmpty() ? u"♪"_q : line.text,
			metrics,
			rect.width()));
		heights.push_back(int(layouts.back().size()) * lineHeight);
	}

	auto current = -1;
	const auto now = position();
	if (synced) {
		for (auto k = 0, count = int(lines.size()); k != count; ++k) {
			if (lines[k].start <= now) {
				current = k;
			} else {
				break;
			}
		}
	}

	// Scroll target: current line centred.
	auto target = 0.;
	if (synced) {
		auto y = 0;
		for (auto k = 0; k < std::max(current, 0); ++k) {
			y += heights[k] + gap;
		}
		const auto currentHeight = heights.empty()
			? 0
			: heights[std::max(current, 0)];
		target = y + currentHeight / 2. - rect.height() * 0.42;
		if (!_lyricsOffsetValid) {
			_lyricsOffset = target;
			_lyricsOffsetValid = true;
		} else {
			_lyricsOffset += (target - _lyricsOffset) * 0.12;
		}
	} else {
		auto totalHeight = 0;
		for (const auto h : heights) {
			totalHeight += h + gap;
		}
		_plainScroll = std::clamp(
			_plainScroll,
			0,
			std::max(totalHeight - rect.height() + S(40), 0));
		_lyricsOffset = _plainScroll - S(20);
	}

	auto y = rect.y() - int(std::round(_lyricsOffset));
	for (auto k = 0, count = int(lines.size()); k != count; ++k) {
		const auto &rows = layouts[k];
		const auto blockHeight = heights[k];
		if (y + blockHeight < rect.y() || y > rect.bottom()) {
			y += blockHeight + gap;
			continue;
		}
		// Edge fade.
		const auto centerY = y + blockHeight / 2.;
		const auto edge = rect.height() * 0.16;
		auto fade = 1.;
		if (centerY < rect.y() + edge) {
			fade = std::clamp((centerY - rect.y()) / edge, 0., 1.);
		} else if (centerY > rect.bottom() - edge) {
			fade = std::clamp((rect.bottom() - centerY) / edge, 0., 1.);
		}
		const auto isCurrent = synced && (k == current);
		const auto dim = synced
			? ((k < current) ? 0.28 : 0.38)
			: 0.85;

		// Karaoke progress within the current line.
		auto highlighted = 0.;
		if (isCurrent) {
			const auto start = lines[k].start;
			const auto end = (k + 1 < count)
				? lines[k + 1].start
				: (start + 5000);
			const auto duration = std::max(end - start, crl::time(1));
			const auto progress = std::clamp(
				(now - start) / float64(duration) * 1.15,
				0.,
				1.);
			auto totalWidth = 0;
			for (const auto &row : rows) {
				totalWidth += row.width;
			}
			highlighted = progress * totalWidth;
		}

		auto rowY = y;
		auto rowStart = 0.;
		for (const auto &row : rows) {
			const auto rowRect = QRect(rect.x(), rowY, rect.width(), lineHeight);
			auto color = White(int(255 * dim * fade));
			if (isCurrent) {
				color = White(int(255 * 0.45 * fade));
			}
			p.setPen(color);
			p.drawText(rowRect, Qt::AlignLeft | Qt::AlignVCenter, row.text);
			if (isCurrent) {
				const auto lit = std::clamp(highlighted - rowStart, 0., float64(row.width));
				if (lit > 0.) {
					p.save();
					p.setClipRect(QRectF(rect.x(), rowY, lit, lineHeight), Qt::IntersectClip);
					p.setPen(White(int(255 * fade)));
					p.drawText(rowRect, Qt::AlignLeft | Qt::AlignVCenter, row.text);
					p.restore();
				}
				rowStart += row.width;
			}
			rowY += lineHeight;
		}
		if (synced) {
			const auto start = lines[k].start;
			addHit(QRect(rect.x(), y, rect.width(), blockHeight), [=] {
				const auto total = length();
				if (total > 0) {
					instance()->startSeeking(kSong);
					instance()->finishSeeking(
						kSong,
						std::clamp(start / float64(total), 0., 1.));
				}
			});
		}
		y += blockHeight + gap;
	}

	p.setFont(Font(11));
	p.setPen(White(90));
	p.drawText(
		QRect(rect.x(), rect.bottom() - S(18), rect.width(), S(18)),
		Qt::AlignLeft | Qt::AlignVCenter,
		u"Текст: LRCLIB"_q);
}

int FullPlayer::paintHeader(QPainter &p, QRect rect, int top, const QString &text) {
	p.setPen(White());
	p.setFont(Font(22, true));
	p.drawText(
		QRect(rect.x(), top, rect.width(), S(34)),
		Qt::AlignLeft | Qt::AlignVCenter,
		text);
	return top + S(46);
}

int FullPlayer::paintGrid(
		QPainter &p,
		QRect rect,
		int top,
		const std::vector<Track> &tracks) {
	const auto columns = 4;
	const auto gap = S(20);
	const auto cell = (rect.width() - gap * (columns - 1)) / columns;
	const auto side = std::min(cell, S(220));
	const auto cardHeight = side + S(56);
	for (auto k = 0, count = int(tracks.size()); k != count; ++k) {
		const auto &track = tracks[k];
		const auto x = rect.x() + (k % columns) * (cell + gap);
		const auto y = top + (k / columns) * (cardHeight + gap);
		const auto coverRect = QRect(x, y, side, side);
		const auto card = QRect(x, y, side, cardHeight);
		PaintCover(p, coverRect, cover(track), S(14));
		const auto current = (track.document == _track.document);
		if (_hover == card || current) {
			const auto c = QPointF(coverRect.right() - S(30), coverRect.bottom() - S(30));
			p.setPen(Qt::NoPen);
			p.setBrush(Blue());
			p.drawEllipse(c, S(22), S(22));
			if (current && playing()) {
				PaintPause(p, c, S(16), White());
			} else {
				PaintPlay(p, c + QPointF(S(2), 0), S(16), White());
			}
		}
		p.setPen(current ? Blue() : White());
		p.setFont(Font(14, true));
		p.drawText(
			QRect(x, y + side + S(8), side, S(22)),
			Qt::AlignLeft | Qt::AlignVCenter,
			QFontMetrics(p.font()).elidedText(track.title, Qt::ElideRight, side));
		p.setPen(White(150));
		p.setFont(Font(12));
		p.drawText(
			QRect(x, y + side + S(30), side, S(18)),
			Qt::AlignLeft | Qt::AlignVCenter,
			QFontMetrics(p.font()).elidedText(track.performer, Qt::ElideRight, side));
		const auto copy = track;
		addHit(card, [=] { play(copy); });
	}
	const auto rows = (int(tracks.size()) + columns - 1) / columns;
	return top + rows * (cardHeight + gap);
}

int FullPlayer::paintTrackList(
		QPainter &p,
		QRect rect,
		int top,
		const std::vector<Track> &tracks) {
	const auto rowHeight = S(64);
	for (const auto &track : tracks) {
		const auto row = QRect(rect.x(), top, rect.width(), rowHeight);
		const auto current = (track.document == _track.document
			&& track.context == _track.context);
		if (current || _hover == row) {
			p.setPen(Qt::NoPen);
			p.setBrush(White(current ? 18 : 10));
			p.drawRoundedRect(row, S(12), S(12));
		}
		const auto coverRect = QRect(row.x() + S(10), row.y() + S(8), S(48), S(48));
		PaintCover(p, coverRect, cover(track), S(8));
		if (current) {
			p.setPen(Qt::NoPen);
			p.setBrush(QColor(0, 0, 0, 120));
			p.drawRoundedRect(coverRect, S(8), S(8));
			PaintEqualizer(
				p,
				QRectF(coverRect).adjusted(S(14), S(14), -S(14), -S(14)),
				Blue(),
				_now,
				playing());
		}
		const auto textLeft = coverRect.right() + S(14);
		const auto textWidth = row.right() - S(140) - textLeft;
		p.setPen(current ? Blue() : White());
		p.setFont(Font(15, true));
		p.drawText(
			QRect(textLeft, row.y() + S(10), textWidth, S(22)),
			Qt::AlignLeft | Qt::AlignVCenter,
			QFontMetrics(p.font()).elidedText(track.title, Qt::ElideRight, textWidth));
		p.setPen(White(150));
		p.setFont(Font(13));
		p.drawText(
			QRect(textLeft, row.y() + S(33), textWidth, S(20)),
			Qt::AlignLeft | Qt::AlignVCenter,
			QFontMetrics(p.font()).elidedText(track.performer, Qt::ElideRight, textWidth));

		p.setPen(White(150));
		p.setFont(Font(13));
		p.drawText(
			QRect(row.right() - S(70), row.y(), S(56), rowHeight),
			Qt::AlignRight | Qt::AlignVCenter,
			FormatMs(track.duration));
		const auto heart = QRect(row.right() - S(116), row.center().y() - S(16), S(32), S(32));
		const auto on = liked(track);
		PaintHeart(p, QRectF(heart).center(), S(16), on ? Accent() : White(150), on);
		const auto copy = track;
		addHit(heart, [=] { toggleLike(copy); });
		addHit(row, [=] { play(copy); });
		top += rowHeight + S(4);
	}
	return top;
}

int FullPlayer::paintConnectCard(
		QPainter &p,
		QRect rect,
		int top,
		const QString &subtitle) {
	const auto card = QRect(rect.x(), top, rect.width(), S(84));
	p.setPen(Qt::NoPen);
	p.setBrush(White(14));
	p.drawRoundedRect(card, S(16), S(16));
	const auto logo = QRect(card.x() + S(18), card.center().y() - S(24), S(48), S(48));
	p.setBrush(QColor(255, 85, 0));
	p.drawEllipse(logo);
	p.setPen(IconPen(White(), S(2)));
	for (auto k = 0; k != 4; ++k) {
		const auto x = logo.x() + S(13) + k * S(5);
		const auto h = S(6) + k * S(3);
		p.drawLine(x, logo.center().y() + S(8) - h, x, logo.center().y() + S(8));
	}
	p.setPen(White());
	p.setFont(Font(16, true));
	p.drawText(
		QRect(logo.right() + S(16), card.y() + S(18), card.width() - S(300), S(24)),
		Qt::AlignLeft | Qt::AlignVCenter,
		u"Connect SoundCloud"_q);
	p.setPen(White(150));
	p.setFont(Font(13));
	p.drawText(
		QRect(logo.right() + S(16), card.y() + S(44), card.width() - S(300), S(20)),
		Qt::AlignLeft | Qt::AlignVCenter,
		subtitle);
	const auto button = QRect(card.right() - S(150), card.center().y() - S(18), S(130), S(36));
	p.setPen(Qt::NoPen);
	p.setBrush((_hover == button) ? QColor(255, 110, 40) : QColor(255, 85, 0));
	p.drawRoundedRect(button, S(18), S(18));
	p.setPen(White());
	p.setFont(Font(14, true));
	p.drawText(button, Qt::AlignCenter, u"Подключить"_q);
	addHit(button, [=] {
		notice(u"SoundCloud появится в следующем обновлении"_q);
	});
	return card.bottom() + S(24);
}

void FullPlayer::paintHome(QPainter &p, QRect rect) {
	const auto inner = rect.adjusted(S(64), S(8), -S(64), 0);
	auto top = inner.y() - _scroll[Tab::Home];
	top = paintHeader(p, inner, top, u"Недавно"_q);
	auto recent = std::vector<Track>();
	if (_track) {
		recent.push_back(_track);
	}
	for (const auto &track : _queue) {
		if (int(recent.size()) >= 8) {
			break;
		} else if (track.document != _track.document) {
			recent.push_back(track);
		}
	}
	if (recent.empty()) {
		p.setPen(White(150));
		p.setFont(Font(14));
		p.drawText(
			QRect(inner.x(), top, inner.width(), S(30)),
			Qt::AlignLeft | Qt::AlignVCenter,
			u"Включите трек в любом чате, и он появится здесь"_q);
		top += S(50);
	} else {
		top = paintGrid(p, inner, top, recent);
	}
	top = paintHeader(p, inner, top + S(8), u"Trending"_q);
	top = paintConnectCard(p, inner, top, u"Тренды и рекомендации SoundCloud"_q);
	top = paintHeader(p, inner, top, u"Избранное"_q);
	const auto likedList = likedTracks();
	if (likedList.empty()) {
		p.setPen(White(150));
		p.setFont(Font(14));
		p.drawText(
			QRect(inner.x(), top, inner.width(), S(30)),
			Qt::AlignLeft | Qt::AlignVCenter,
			u"Нажмите ♥, чтобы добавить трек в избранное"_q);
		top += S(50);
	} else {
		top = paintGrid(p, inner, top, likedList);
	}
	_contentHeight = top + _scroll[Tab::Home] - inner.y();
}

void FullPlayer::paintSearch(QPainter &p, QRect rect) {
	const auto inner = rect.adjusted(S(64), S(8), -S(64), 0);
	auto top = inner.y();

	const auto field = QRect(inner.x(), top, inner.width(), S(48));
	p.setPen(Qt::NoPen);
	p.setBrush(White(18));
	p.drawRoundedRect(field, S(24), S(24));
	PaintSearchIcon(p, QPointF(field.x() + S(28), field.center().y()), S(18), White(170));
	p.setFont(Font(15));
	const auto textRect = field.adjusted(S(52), 0, -S(20), 0);
	if (_query.isEmpty()) {
		p.setPen(White(120));
		p.drawText(
			textRect,
			Qt::AlignLeft | Qt::AlignVCenter,
			_searchSoundCloud ? u"Search on SoundCloud"_q : u"Поиск по музыке из чатов"_q);
	} else {
		p.setPen(White());
		p.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, _query);
	}
	if ((_now / 530) % 2 == 0) {
		const auto x = textRect.x()
			+ (_query.isEmpty() ? 0 : QFontMetrics(p.font()).horizontalAdvance(_query))
			+ S(1);
		p.setPen(IconPen(White(200), S(1)));
		p.drawLine(x, field.center().y() - S(10), x, field.center().y() + S(10));
	}
	top = field.bottom() + S(16);

	// Filters.
	const auto chip = [&](int &x, const QString &text, bool active, Fn<void()> action) {
		p.setFont(Font(13, true));
		const auto w = QFontMetrics(p.font()).horizontalAdvance(text) + S(32);
		const auto r = QRect(x, top, w, S(34));
		p.setPen(Qt::NoPen);
		p.setBrush(active ? Blue() : White((_hover == r) ? 28 : 16));
		p.drawRoundedRect(r, S(17), S(17));
		p.setPen(White(active ? 255 : 200));
		p.drawText(r, Qt::AlignCenter, text);
		addHit(r, std::move(action));
		x += w + S(8);
	};
	auto x = inner.x();
	chip(x, u"SoundCloud"_q, _searchSoundCloud, [=] {
		_searchSoundCloud = true;
		update();
	});
	chip(x, u"From chats"_q, !_searchSoundCloud, [=] {
		_searchSoundCloud = false;
		update();
	});
	x += S(16);
	chip(x, u"Tracks"_q, !_searchAlbums, [=] { _searchAlbums = false; update(); });
	chip(x, u"Albums"_q, _searchAlbums, [=] { _searchAlbums = true; update(); });
	top += S(34) + S(24);

	const auto results = (_searchSoundCloud || _searchAlbums)
		? std::vector<Track>()
		: searchResults();
	if (results.empty()) {
		const auto area = QRect(inner.x(), top, inner.width(), inner.bottom() - top);
		const auto c = QPointF(area.center().x(), area.y() + area.height() * 0.35);
		p.setPen(Qt::NoPen);
		p.setBrush(White(14));
		p.drawEllipse(c, S(56), S(56));
		PaintSearchIcon(p, c, S(44), White(120));
		p.setPen(White(150));
		p.setFont(Font(15));
		const auto text = _searchSoundCloud
			? u"Поиск SoundCloud появится в следующем обновлении"_q
			: _query.isEmpty()
			? u"Looks like there is nothing here.. type something to search"_q
			: u"Ничего не найдено"_q;
		p.drawText(
			QRect(area.x(), int(c.y()) + S(72), area.width(), S(30)),
			Qt::AlignHCenter | Qt::AlignVCenter,
			text);
		_contentHeight = 0;
		return;
	}
	p.save();
	p.setClipRect(QRect(inner.x(), top, inner.width(), rect.bottom() - top), Qt::IntersectClip);
	const auto end = paintTrackList(
		p,
		QRect(inner.x(), 0, inner.width(), 0),
		top - _scroll[Tab::Search],
		results);
	p.restore();
	_contentHeight = end + _scroll[Tab::Search] - inner.y();
}

void FullPlayer::paintLibrary(QPainter &p, QRect rect) {
	const auto inner = rect.adjusted(S(64), S(8), -S(64), 0);
	auto top = inner.y() - _scroll[Tab::Library];
	top = paintConnectCard(p, inner, top, u"Лайки и рекомендации из аккаунта"_q);
	top = paintHeader(p, inner, top, u"Понравившиеся треки"_q);
	const auto likedList = likedTracks();
	if (likedList.empty()) {
		p.setPen(White(150));
		p.setFont(Font(14));
		p.drawText(
			QRect(inner.x(), top, inner.width(), S(30)),
			Qt::AlignLeft | Qt::AlignVCenter,
			u"Здесь появятся треки, которые вы отметили ♥"_q);
		top += S(50);
	} else {
		top = paintTrackList(p, inner, top, likedList);
	}
	_contentHeight = top + _scroll[Tab::Library] - inner.y();
}

void FullPlayer::paintPlaylists(QPainter &p, QRect rect) {
	const auto inner = rect.adjusted(S(64), S(8), -S(64), 0);
	auto top = inner.y() - _scroll[Tab::Playlists];
	const auto create = QRect(inner.x(), top, S(220), S(220));
	p.setPen(Qt::NoPen);
	p.setBrush(White((_hover == create) ? 26 : 16));
	p.drawRoundedRect(create, S(16), S(16));
	p.setPen(IconPen(White(220), S(3)));
	const auto c = QRectF(create).center() - QPointF(0, S(16));
	p.drawLine(c - QPointF(S(18), 0), c + QPointF(S(18), 0));
	p.drawLine(c - QPointF(0, S(18)), c + QPointF(0, S(18)));
	p.setPen(White());
	p.setFont(Font(15, true));
	p.drawText(
		QRect(create.x(), int(c.y()) + S(34), create.width(), S(24)),
		Qt::AlignHCenter | Qt::AlignVCenter,
		u"Создать плейлист"_q);
	addHit(create, [=] {
		notice(u"Плейлисты появятся в следующем обновлении"_q);
	});
	top = create.bottom() + S(28);
	top = paintConnectCard(p, inner, top, u"Плейлисты из аккаунта SoundCloud"_q);
	_contentHeight = top + _scroll[Tab::Playlists] - inner.y();
}

void FullPlayer::paintQueue(QPainter &p, QRect rect) {
	const auto inner = rect.adjusted(S(64), S(8), -S(64), 0);
	auto top = inner.y() - _scroll[Tab::Queue];
	top = paintHeader(p, inner, top, u"Queue"_q);
	if (_queue.empty()) {
		p.setPen(White(150));
		p.setFont(Font(14));
		p.drawText(
			QRect(inner.x(), top, inner.width(), S(30)),
			Qt::AlignLeft | Qt::AlignVCenter,
			_track
				? u"Очередь пуста"_q
				: u"Включите трек в чате — очередь соберётся из музыки этого чата"_q);
		top += S(50);
	} else {
		top = paintTrackList(p, inner, top, _queue);
	}
	_contentHeight = top + _scroll[Tab::Queue] - inner.y();
}

void FullPlayer::paintNotice(QPainter &p) {
	if (_notice.isEmpty()) {
		return;
	}
	p.setFont(Font(14, true));
	const auto w = QFontMetrics(p.font()).horizontalAdvance(_notice) + S(40);
	const auto r = QRect((width() - w) / 2, height() - S(180), w, S(40));
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(0, 0, 0, 200));
	p.drawRoundedRect(r, S(20), S(20));
	p.setPen(White());
	p.drawText(r, Qt::AlignCenter, _notice);
}

void FullPlayer::mouseMoveEvent(QMouseEvent *e) {
	_mouse = e->pos();
	if (_seeking && _progressRect.width() > 0) {
		_seekProgress = std::clamp(
			(_mouse.x() - _progressRect.x()) / float64(_progressRect.width()),
			0.,
			1.);
		update();
		return;
	}
	if (_volumeDragging && _volumeRect.width() > S(12)) {
		const auto value = std::clamp(
			(_mouse.x() - _volumeRect.x() - S(6))
				/ float64(_volumeRect.width() - S(12)),
			0.,
			1.);
		Media::Player::mixer()->setSongVolume(value);
		Core::App().settings().setSongVolume(value);
		update();
		return;
	}
	auto hover = QRect();
	for (auto i = _hits.rbegin(); i != _hits.rend(); ++i) {
		if (i->rect.contains(_mouse)) {
			hover = i->rect;
			break;
		}
	}
	const auto active = !hover.isNull()
		|| _progressRect.contains(_mouse)
		|| _volumeRect.contains(_mouse);
	setCursor(active ? Qt::PointingHandCursor : Qt::ArrowCursor);
	if (_hover != hover) {
		_hover = hover;
		update();
	}
}

void FullPlayer::mousePressEvent(QMouseEvent *e) {
	if (e->button() != Qt::LeftButton) {
		return;
	}
	_mouse = e->pos();
	if (_track && _progressRect.contains(_mouse)) {
		_seeking = true;
		_seekProgress = std::clamp(
			(_mouse.x() - _progressRect.x()) / float64(_progressRect.width()),
			0.,
			1.);
		instance()->startSeeking(kSong);
		update();
		return;
	}
	if (_volumeRect.contains(_mouse)) {
		_volumeDragging = true;
		mouseMoveEvent(e);
		return;
	}
}

void FullPlayer::mouseReleaseEvent(QMouseEvent *e) {
	if (e->button() != Qt::LeftButton) {
		return;
	}
	_mouse = e->pos();
	if (_seeking) {
		_seeking = false;
		instance()->finishSeeking(kSong, _seekProgress);
		update();
		return;
	}
	if (_volumeDragging) {
		_volumeDragging = false;
		Core::App().saveSettingsDelayed();
		return;
	}
	for (auto i = _hits.rbegin(); i != _hits.rend(); ++i) {
		if (i->rect.contains(_mouse)) {
			const auto action = i->action;
			if (action) {
				action();
			}
			break;
		}
	}
	update();
}

void FullPlayer::wheelEvent(QWheelEvent *e) {
	const auto delta = e->angleDelta().y();
	if (_tab == Tab::NowPlaying) {
		_plainScroll -= delta / 2;
	} else {
		auto &scroll = _scroll[_tab];
		const auto visible = height() - S(76) - S(136);
		scroll = std::clamp(
			scroll - delta / 2,
			0,
			std::max(_contentHeight - visible + S(24), 0));
	}
	update();
	e->accept();
}

void FullPlayer::keyPressEvent(QKeyEvent *e) {
	const auto key = e->key();
	if (_tab == Tab::Search) {
		if (key == Qt::Key_Escape && !_query.isEmpty()) {
			_query = QString();
		} else if (key == Qt::Key_Backspace) {
			_query.chop(1);
		} else if (key == Qt::Key_Escape) {
			close();
			return;
		} else if (!e->text().isEmpty() && e->text().at(0).isPrint()) {
			_query += e->text();
		}
		_scroll[Tab::Search] = 0;
		update();
		return;
	}
	if (key == Qt::Key_Escape) {
		close();
	} else if (key == Qt::Key_Space) {
		instance()->playPause(kSong);
	} else if (key == Qt::Key_Right) {
		instance()->next(kSong);
	} else if (key == Qt::Key_Left) {
		instance()->previous(kSong);
	} else {
		RpWidget::keyPressEvent(e);
	}
}

void FullPlayer::leaveEventHook(QEvent *e) {
	if (!_hover.isNull()) {
		_hover = QRect();
		update();
	}
}

} // namespace

void ShowFullPlayer(not_null<Window::SessionController*> controller) {
	const auto body = controller->widget()->bodyWidget();
	auto &current = Current();
	if (current && current->parentWidget() != body) {
		current->deleteLater();
		current = nullptr;
	}
	if (!current) {
		const auto player = new FullPlayer(body, controller);
		current = player;
		body->sizeValue(
		) | rpl::on_next([=](QSize size) {
			player->setGeometry(QRect(QPoint(), size));
		}, player->lifetime());
		controller->lifetime().add([=] {
			if (const auto strong = Current().data()) {
				strong->deleteLater();
			}
		});
	}
	current->showAnimated();
}

void HideFullPlayer() {
	if (const auto strong = Current().data()) {
		strong->hide();
		strong->deleteLater();
	}
}

} // namespace DeltaGram::Music
