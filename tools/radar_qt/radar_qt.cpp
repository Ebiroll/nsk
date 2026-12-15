// Qt viewer for Sparse IQ frames streamed from the ESP32-S3 over USB CDC, or
// from NSK's a121_iq over TCP (the same frame format, port 5121).
// Copied from the radar-esp32 project's client/radar_qt.cpp; the TCP input is
// the only change.
//
// Build (Qt5): g++ -std=c++17 -O2 -fPIC radar_qt.cpp -o radar_qt $(pkg-config --cflags --libs Qt5Widgets) -lpthread
// Build (Qt6): swap Qt5Widgets for Qt6Widgets
// Or:          qmake radar_qt.pro && make -j4
//
// Run:
//   ./radar_qt /dev/ttyACM0
//   ./radar_qt /dev/ttyACM0 --bg sweep --amp-max 5000 --bin 40
//   ./radar_qt capture.bin                       (replay)
//   ./radar_qt 192.168.1.135                     (NSK: runio a121_iq; port 5121)
//   ./radar_qt 192.168.1.135:5121 --save room.bin
//
// Keys:
//   a          toggle amplitude autoscale (off by default)
//   up/down    scale the amplitude ceiling by 1.5x
//   r          reset the waterfall and Doppler normalisation
//
// Panels: amplitude vs range, range-time waterfall, range-Doppler, phase vs time.

#include <QApplication>
#include <QColor>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QString>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

namespace {

constexpr std::uint32_t kMagic = 0xA121F00Du;
constexpr std::uint16_t kVersion = 1;
constexpr double kPointSpacingM = 2.5e-3;
constexpr double kWavelengthM = 4.955e-3;  // 60.5 GHz
constexpr std::uint32_t kMaxPayload = 1u << 20;
constexpr std::size_t kWaterfallCols = 600;
constexpr std::size_t kPhaseHistory = 600;

#pragma pack(push, 1)
struct FrameHeader {
	std::uint32_t magic;
	std::uint16_t version;
	std::uint16_t header_len;
	std::uint32_t frame_index;
	std::uint32_t timestamp_us;
	std::uint16_t sweeps_per_frame;
	std::uint16_t num_points;
	std::uint16_t start_point;
	std::uint16_t step_length;
	std::uint32_t payload_bytes;
	std::uint32_t sweep_rate_hz;  // 0 if the firmware does not report it
};
#pragma pack(pop)

static_assert(sizeof(FrameHeader) == 32, "frame header must be 32 bytes");

enum class Bg { kEma, kSweep, kNone };

// ------------------------------------------------------------------- fft

bool is_power_of_two(std::size_t n) { return n && ((n & (n - 1)) == 0); }

// In-place iterative radix-2 FFT. n must be a power of two.
void fft(std::vector<std::complex<float>> &a) {
	const std::size_t n = a.size();
	for (std::size_t i = 1, j = 0; i < n; i++) {
		std::size_t bit = n >> 1;
		for (; j & bit; bit >>= 1) {
			j ^= bit;
		}
		j ^= bit;
		if (i < j) {
			std::swap(a[i], a[j]);
		}
	}

	for (std::size_t len = 2; len <= n; len <<= 1) {
		const double ang = -2.0 * M_PI / static_cast<double>(len);
		const std::complex<float> wl(static_cast<float>(std::cos(ang)),
		                             static_cast<float>(std::sin(ang)));
		for (std::size_t i = 0; i < n; i += len) {
			std::complex<float> w(1.0f, 0.0f);
			for (std::size_t k = 0; k < len / 2; k++) {
				const std::complex<float> u = a[i + k];
				const std::complex<float> v = a[i + k + len / 2] * w;
				a[i + k] = u + v;
				a[i + k + len / 2] = u - v;
				w *= wl;
			}
		}
	}
}

// --------------------------------------------------------------- transport

class Serial {
public:
	Serial(const std::string &path, std::atomic<bool> *running) : running_(running) {
		// Not a file or device on this machine: a host, or host:port, to connect to.
		struct stat st{};
		if (::stat(path.c_str(), &st) != 0 && path.find('/') == std::string::npos) {
			const std::size_t colon = path.rfind(':');
			const std::string host = path.substr(0, colon);
			const std::string service = colon == std::string::npos ? "5121" : path.substr(colon + 1);
			addrinfo hints{};
			hints.ai_socktype = SOCK_STREAM;
			addrinfo *res = nullptr;
			if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0 || res == nullptr) {
				std::fprintf(stderr, "cannot resolve %s\n", path.c_str());
				return;
			}
			for (addrinfo *a = res; a != nullptr && fd_ < 0; a = a->ai_next) {
				fd_ = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
				if (fd_ >= 0 && ::connect(fd_, a->ai_addr, a->ai_addrlen) != 0) {
					::close(fd_);
					fd_ = -1;
				}
			}
			::freeaddrinfo(res);
			if (fd_ < 0) {
				std::perror(("connect " + path).c_str());
			}
			return;
		}

		fd_ = ::open(path.c_str(), O_RDONLY | O_NOCTTY);
		if (fd_ < 0) {
			std::perror(("open " + path).c_str());
			return;
		}

		is_tty_ = ::isatty(fd_) != 0;
		if (!is_tty_) {
			return;
		}

		termios tio{};
		if (::tcgetattr(fd_, &tio) != 0) {
			std::perror("tcgetattr");
			::close(fd_);
			fd_ = -1;
			return;
		}

		::cfmakeraw(&tio);
		tio.c_cc[VMIN] = 0;
		tio.c_cc[VTIME] = 2;

		if (::tcsetattr(fd_, TCSANOW, &tio) != 0) {
			std::perror("tcsetattr");
			::close(fd_);
			fd_ = -1;
		}
	}

	~Serial() {
		if (fd_ >= 0) {
			::close(fd_);
		}
	}

	bool ok() const { return fd_ >= 0; }

	bool read_exact(std::uint8_t *buf, std::size_t n) {
		std::size_t got = 0;
		while (got < n) {
			if (!running_->load()) {
				return false;
			}
			ssize_t r = ::read(fd_, buf + got, n - got);
			if (r < 0) {
				if (errno == EINTR) {
					continue;
				}
				std::perror("read");
				return false;
			}
			if (r == 0) {
				if (is_tty_) {
					continue;
				}
				return false;
			}
			got += static_cast<std::size_t>(r);
		}
		return true;
	}

private:
	int fd_ = -1;
	bool is_tty_ = false;
	std::atomic<bool> *running_;
};

bool find_magic(Serial &port) {
	std::uint8_t window[4] = {0, 0, 0, 0};
	std::size_t filled = 0;

	for (;;) {
		std::uint8_t b;
		if (!port.read_exact(&b, 1)) {
			return false;
		}
		window[0] = window[1];
		window[1] = window[2];
		window[2] = window[3];
		window[3] = b;

		if (filled < 4) {
			filled++;
		}
		if (filled < 4) {
			continue;
		}

		const std::uint32_t candidate = static_cast<std::uint32_t>(window[0]) |
		                                (static_cast<std::uint32_t>(window[1]) << 8) |
		                                (static_cast<std::uint32_t>(window[2]) << 16) |
		                                (static_cast<std::uint32_t>(window[3]) << 24);
		if (candidate == kMagic) {
			return true;
		}
	}
}

enum class ReadResult { kOk, kResync, kFatal };

struct Frame {
	FrameHeader header{};
	std::vector<std::complex<float>> iq;
};

ReadResult read_frame(Serial &port, Frame &out, std::vector<std::uint8_t> &raw, std::string &why) {
	if (!find_magic(port)) {
		why = "stream ended";
		return ReadResult::kFatal;
	}

	FrameHeader h{};
	h.magic = kMagic;
	auto *tail = reinterpret_cast<std::uint8_t *>(&h) + 4;
	if (!port.read_exact(tail, sizeof(FrameHeader) - 4)) {
		why = "stream ended mid-header";
		return ReadResult::kFatal;
	}

	if (h.version != kVersion) {
		why = "unknown version " + std::to_string(h.version);
		return ReadResult::kResync;
	}
	if (h.header_len != sizeof(FrameHeader)) {
		why = "bad header length";
		return ReadResult::kResync;
	}
	if (h.payload_bytes == 0 || h.payload_bytes > kMaxPayload) {
		why = "implausible payload size";
		return ReadResult::kResync;
	}

	const std::uint32_t expected =
	    static_cast<std::uint32_t>(h.sweeps_per_frame) * h.num_points * 4u;
	if (h.payload_bytes != expected) {
		why = "payload size mismatch";
		return ReadResult::kResync;
	}

	raw.resize(h.payload_bytes);
	if (!port.read_exact(raw.data(), raw.size())) {
		why = "stream ended mid-payload";
		return ReadResult::kFatal;
	}

	std::uint32_t lead;
	std::memcpy(&lead, raw.data(), sizeof(lead));
	if (lead == kMagic) {
		why = "headers without payloads";
		return ReadResult::kResync;
	}

	const std::size_t samples = static_cast<std::size_t>(h.sweeps_per_frame) * h.num_points;
	out.header = h;
	out.iq.resize(samples);
	const auto *words = reinterpret_cast<const std::int16_t *>(raw.data());
	for (std::size_t i = 0; i < samples; i++) {
		out.iq[i] = {static_cast<float>(words[2 * i]), static_cast<float>(words[2 * i + 1])};
	}

	return ReadResult::kOk;
}

// ------------------------------------------------------------ shared state

struct Shared {
	std::mutex m;
	std::uint64_t seq = 0;

	FrameHeader header{};
	std::vector<float> raw_amp;
	std::vector<float> proc_amp;
	std::vector<float> doppler;  // num_points * sweeps, doppler-major per bin
	std::size_t doppler_bins = 0;
	float doppler_max = 1.0f;
	std::size_t peak = 0;
	std::size_t tracked_bin = 0;

	std::deque<std::vector<float>> waterfall;
	std::deque<float> phase_hist;
	float waterfall_max = 1.0f;

	double fps = 0.0;
	std::uint64_t gaps = 0;
	std::uint64_t resyncs = 0;
	std::string status;
	bool have_data = false;
	bool reset_scales = false;
};

struct Options {
	std::string port;
	Bg bg = Bg::kEma;
	float bg_alpha = 0.02f;
	int fixed_bin = -1;
	std::string save_path;
	double amp_max = 8000.0;
	bool autoscale = false;
};

// -------------------------------------------------------------- reader loop

void reader_loop(Options opt, Shared *shared, std::atomic<bool> *running) {
	Serial port(opt.port, running);
	if (!port.ok()) {
		std::lock_guard<std::mutex> lk(shared->m);
		shared->status = "cannot open " + opt.port;
		return;
	}

	std::ofstream sink;
	if (!opt.save_path.empty()) {
		sink.open(opt.save_path, std::ios::binary);
	}

	Frame frame;
	std::vector<std::uint8_t> raw;
	std::vector<std::complex<float>> mean_sweep;
	std::vector<std::complex<float>> background;
	std::vector<std::complex<float>> col;
	std::vector<float> raw_amp;
	std::vector<float> proc_amp;
	std::vector<float> doppler;
	std::string why;

	std::uint64_t frames = 0;
	std::uint64_t gaps = 0;
	std::uint64_t resyncs = 0;
	std::uint64_t saved = 0;
	bool have_last = false;
	std::uint32_t last_index = 0;

	std::size_t last_bin = static_cast<std::size_t>(-1);
	double unwrapped = 0.0;
	double prev_phase = 0.0;
	bool have_prev = false;

	auto t0 = std::chrono::steady_clock::now();
	double fps = 0.0;

	while (running->load()) {
		ReadResult r = read_frame(port, frame, raw, why);
		if (r == ReadResult::kFatal) {
			std::lock_guard<std::mutex> lk(shared->m);
			shared->status = why;
			break;
		}
		if (r == ReadResult::kResync) {
			resyncs++;
			continue;
		}

		const auto &h = frame.header;
		const std::size_t pts = h.num_points;
		const std::size_t sw = h.sweeps_per_frame;

		if (have_last && h.frame_index != last_index + 1) {
			gaps += h.frame_index - last_index - 1;
		}
		last_index = h.frame_index;
		have_last = true;
		frames++;

		if (sink) {
			sink.write(reinterpret_cast<const char *>(&h), sizeof(h));
			sink.write(reinterpret_cast<const char *>(raw.data()),
			           static_cast<std::streamsize>(raw.size()));
			saved++;
		}

		mean_sweep.assign(pts, {0.0f, 0.0f});
		for (std::size_t s = 0; s < sw; s++) {
			for (std::size_t p = 0; p < pts; p++) {
				mean_sweep[p] += frame.iq[s * pts + p];
			}
		}
		for (auto &v : mean_sweep) {
			v /= static_cast<float>(sw);
		}

		raw_amp.assign(pts, 0.0f);
		for (std::size_t p = 0; p < pts; p++) {
			raw_amp[p] = std::abs(mean_sweep[p]);
		}

		proc_amp.assign(pts, 0.0f);
		switch (opt.bg) {
		case Bg::kSweep:
			for (std::size_t s = 0; s < sw; s++) {
				for (std::size_t p = 0; p < pts; p++) {
					proc_amp[p] += std::abs(frame.iq[s * pts + p] - mean_sweep[p]);
				}
			}
			for (auto &a : proc_amp) {
				a /= static_cast<float>(sw);
			}
			break;
		case Bg::kEma:
			if (background.size() != pts) {
				background = mean_sweep;
			} else {
				for (std::size_t p = 0; p < pts; p++) {
					background[p] += opt.bg_alpha * (mean_sweep[p] - background[p]);
				}
			}
			for (std::size_t p = 0; p < pts; p++) {
				proc_amp[p] = std::abs(mean_sweep[p] - background[p]);
			}
			break;
		case Bg::kNone:
			proc_amp = raw_amp;
			break;
		}

		// Range-Doppler. Subtracting the sweep mean nulls the zero-velocity
		// bin, which is where the leakage and all static clutter sits.
		std::size_t dbins = 0;
		float dmax = 0.0f;
		if (is_power_of_two(sw) && sw >= 4) {
			dbins = sw;
			doppler.assign(pts * dbins, 0.0f);
			col.resize(sw);
			for (std::size_t p = 0; p < pts; p++) {
				for (std::size_t s = 0; s < sw; s++) {
					col[s] = frame.iq[s * pts + p] - mean_sweep[p];
				}
				// Hann window to keep strong returns from smearing across bins.
				for (std::size_t s = 0; s < sw; s++) {
					const float w =
					    0.5f * (1.0f - std::cos(2.0f * static_cast<float>(M_PI) *
					                            static_cast<float>(s) /
					                            static_cast<float>(sw - 1)));
					col[s] *= w;
				}
				fft(col);
				// fftshift: negative velocities first
				for (std::size_t k = 0; k < dbins; k++) {
					const std::size_t src = (k + dbins / 2) % dbins;
					const float mag = std::abs(col[src]);
					doppler[p * dbins + k] = mag;
					dmax = std::max(dmax, mag);
				}
			}
		}

		const std::size_t peak = static_cast<std::size_t>(
		    std::max_element(proc_amp.begin(), proc_amp.end()) - proc_amp.begin());

		std::size_t bin = peak;
		if (opt.fixed_bin >= 0) {
			bin = std::min(static_cast<std::size_t>(opt.fixed_bin), pts - 1);
		}

		const double cur = std::arg(mean_sweep[bin]);
		if (bin != last_bin || !have_prev) {
			unwrapped = cur;
			last_bin = bin;
			have_prev = true;
		} else {
			double d = cur - prev_phase;
			while (d > M_PI) {
				d -= 2.0 * M_PI;
			}
			while (d < -M_PI) {
				d += 2.0 * M_PI;
			}
			unwrapped += d;
		}
		prev_phase = cur;

		auto now = std::chrono::steady_clock::now();
		const double elapsed = std::chrono::duration<double>(now - t0).count();
		if (elapsed >= 1.0) {
			fps = static_cast<double>(frames) / elapsed;
			frames = 0;
			t0 = now;
		}

		{
			std::lock_guard<std::mutex> lk(shared->m);
			if (shared->reset_scales) {
				shared->waterfall.clear();
				shared->phase_hist.clear();
				shared->waterfall_max = 1.0f;
				shared->doppler_max = 1.0f;
				shared->reset_scales = false;
			}

			shared->header = h;
			shared->raw_amp = raw_amp;
			shared->proc_amp = proc_amp;
			shared->doppler = doppler;
			shared->doppler_bins = dbins;
			shared->peak = peak;
			shared->tracked_bin = bin;
			shared->fps = fps;
			shared->gaps = gaps;
			shared->resyncs = resyncs;
			shared->have_data = true;
			shared->seq++;

			shared->waterfall.push_back(proc_amp);
			if (shared->waterfall.size() > kWaterfallCols) {
				shared->waterfall.pop_front();
			}

			const float col_max = *std::max_element(proc_amp.begin(), proc_amp.end());
			shared->waterfall_max = std::max(col_max, shared->waterfall_max * 0.995f);
			shared->waterfall_max = std::max(shared->waterfall_max, 1.0f);

			shared->doppler_max = std::max(dmax, shared->doppler_max * 0.995f);
			shared->doppler_max = std::max(shared->doppler_max, 1.0f);

			shared->phase_hist.push_back(static_cast<float>(unwrapped));
			if (shared->phase_hist.size() > kPhaseHistory) {
				shared->phase_hist.pop_front();
			}
		}
	}

	if (sink) {
		sink.close();
		std::fprintf(stderr, "wrote %llu frames to %s\n",
		             static_cast<unsigned long long>(saved), opt.save_path.c_str());
	}
}

// ------------------------------------------------------------------ widgets

const QColor kBg(24, 24, 28);
const QColor kAxis(90, 90, 100);
const QColor kText(200, 200, 210);
const QColor kSeriesA(255, 140, 60);
const QColor kSeriesB(120, 190, 255);

const int kLeft = 60;
const int kRight = 10;
const int kTop = 20;
const int kBottom = 22;

QRect plotRect(const QWidget *w) {
	return QRect(kLeft, kTop, w->width() - kLeft - kRight, w->height() - kTop - kBottom);
}

struct Series {
	const std::vector<float> *y = nullptr;
	QColor color = kSeriesA;
	Qt::PenStyle style = Qt::SolidLine;
};

class LinePlot : public QWidget {
public:
	explicit LinePlot(QString title, QWidget *parent = nullptr)
	    : QWidget(parent), title_(std::move(title)) {
		setMinimumHeight(120);
	}

	void configure(double x0, double x1) {
		x0_ = x0;
		x1_ = x1;
	}

	void setFixedY(double lo, double hi) {
		y_lo_ = lo;
		y_hi_ = hi;
		autoscale_ = false;
	}

	void setAutoscale(bool on) { autoscale_ = on; }
	bool autoscale() const { return autoscale_; }
	void setSeries(std::vector<Series> s) { series_ = std::move(s); }
	void setAnnotation(QString t) { annotation_ = std::move(t); }

protected:
	void paintEvent(QPaintEvent *) override {
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing, true);
		p.fillRect(rect(), kBg);

		QRect plot = plotRect(this);
		if (plot.width() <= 10 || plot.height() <= 10) {
			return;
		}

		double lo = y_lo_;
		double hi = y_hi_;
		if (autoscale_) {
			bool any = false;
			for (const auto &s : series_) {
				if (!s.y) {
					continue;
				}
				for (float v : *s.y) {
					if (std::isnan(v)) {
						continue;
					}
					if (!any) {
						lo = hi = v;
						any = true;
					} else {
						lo = std::min<double>(lo, v);
						hi = std::max<double>(hi, v);
					}
				}
			}
			if (!any || hi - lo < 1e-6) {
				hi = lo + 1.0;
			}
			const double pad = 0.08 * (hi - lo);
			lo -= pad;
			hi += pad;
		}

		p.setPen(QPen(kAxis, 1));
		p.drawRect(plot);

		QFont f = p.font();
		f.setPointSizeF(7.5);
		p.setFont(f);

		for (int i = 0; i <= 4; i++) {
			const double frac = i / 4.0;
			const int y = plot.bottom() - static_cast<int>(frac * plot.height());
			p.setPen(QPen(QColor(58, 58, 68), 1, Qt::DotLine));
			p.drawLine(plot.left() + 1, y, plot.right() - 1, y);
			p.setPen(kText);
			p.drawText(QRect(0, y - 8, kLeft - 6, 16), Qt::AlignRight | Qt::AlignVCenter,
			           formatTick(lo + frac * (hi - lo)));
		}

		for (int i = 0; i <= 5; i++) {
			const double frac = i / 5.0;
			const int x = plot.left() + static_cast<int>(frac * plot.width());
			p.setPen(kText);
			p.drawText(QRect(x - 30, plot.bottom() + 3, 60, 16), Qt::AlignCenter,
			           QString::number(x0_ + frac * (x1_ - x0_), 'g', 3));
		}

		for (const auto &s : series_) {
			if (!s.y || s.y->size() < 2) {
				continue;
			}
			p.setPen(QPen(s.color, 1.4, s.style));
			QPainterPath path;
			bool down = false;
			const std::size_t n = s.y->size();
			for (std::size_t i = 0; i < n; i++) {
				const float v = (*s.y)[i];
				if (std::isnan(v)) {
					down = false;
					continue;
				}
				const double fx = static_cast<double>(i) / static_cast<double>(n - 1);
				const double fy = (v - lo) / (hi - lo);
				const QPointF pt(plot.left() + fx * plot.width(),
				                 plot.bottom() - std::clamp(fy, -0.05, 1.05) * plot.height());
				if (down) {
					path.lineTo(pt);
				} else {
					path.moveTo(pt);
					down = true;
				}
			}
			p.drawPath(path);
		}

		p.setPen(kText);
		f.setPointSizeF(8.5);
		p.setFont(f);
		p.drawText(kLeft, 14, title_);
		if (!annotation_.isEmpty()) {
			p.drawText(QRect(plot.left(), 2, plot.width() - 4, 16),
			           Qt::AlignRight | Qt::AlignVCenter, annotation_);
		}
	}

private:
	static QString formatTick(double v) {
		if (std::abs(v) >= 1000.0) {
			return QString::number(v, 'g', 3);
		}
		return QString::number(v, 'f', std::abs(v) < 10.0 ? 2 : 0);
	}

	QString title_;
	QString annotation_;
	double x0_ = 0.0;
	double x1_ = 1.0;
	double y_lo_ = 0.0;
	double y_hi_ = 1.0;
	bool autoscale_ = false;
	std::vector<Series> series_;
};

QRgb colormap(float t) {
	t = std::clamp(t, 0.0f, 1.0f);
	const float stops[4][3] = {
	    {0.02f, 0.01f, 0.06f}, {0.42f, 0.09f, 0.42f}, {0.95f, 0.45f, 0.13f}, {1.0f, 0.97f, 0.85f}};
	const float scaled = t * 3.0f;
	const int i = std::min(2, static_cast<int>(scaled));
	const float f = scaled - static_cast<float>(i);
	const float r = stops[i][0] + f * (stops[i + 1][0] - stops[i][0]);
	const float g = stops[i][1] + f * (stops[i + 1][1] - stops[i][1]);
	const float b = stops[i][2] + f * (stops[i + 1][2] - stops[i][2]);
	return qRgb(static_cast<int>(r * 255), static_cast<int>(g * 255), static_cast<int>(b * 255));
}

// Shared image-panel base: y axis is range, x axis is caller-defined.
class ImagePlot : public QWidget {
public:
	explicit ImagePlot(QString title, QWidget *parent = nullptr)
	    : QWidget(parent), title_(std::move(title)) {
		setMinimumHeight(170);
	}

	void setRange(double r0, double r1) {
		r0_ = r0;
		r1_ = r1;
	}

	void setXAxis(QString label, double x0, double x1, bool ticks) {
		x_label_ = std::move(label);
		x0_ = x0;
		x1_ = x1;
		x_ticks_ = ticks;
	}

protected:
	void paintEvent(QPaintEvent *) override {
		QPainter p(this);
		p.fillRect(rect(), kBg);
		QRect plot = plotRect(this);
		if (plot.width() <= 10 || plot.height() <= 10) {
			return;
		}

		if (!img_.isNull()) {
			p.setRenderHint(QPainter::SmoothPixmapTransform, false);
			p.drawImage(plot, img_);
		}

		p.setPen(QPen(kAxis, 1));
		p.drawRect(plot);

		QFont f = p.font();
		f.setPointSizeF(7.5);
		p.setFont(f);
		p.setPen(kText);
		for (int i = 0; i <= 4; i++) {
			const double frac = i / 4.0;
			const int y = plot.bottom() - static_cast<int>(frac * plot.height());
			p.drawText(QRect(0, y - 8, kLeft - 6, 16), Qt::AlignRight | Qt::AlignVCenter,
			           QString::number(r0_ + frac * (r1_ - r0_), 'f', 2));
		}
		if (x_ticks_) {
			for (int i = 0; i <= 4; i++) {
				const double frac = i / 4.0;
				const int x = plot.left() + static_cast<int>(frac * plot.width());
				p.drawText(QRect(x - 30, plot.bottom() + 3, 60, 16), Qt::AlignCenter,
				           QString::number(x0_ + frac * (x1_ - x0_), 'f', 2));
			}
		}

		f.setPointSizeF(8.5);
		p.setFont(f);
		p.drawText(kLeft, 14, title_);
		if (!x_label_.isEmpty()) {
			p.drawText(QRect(plot.left(), 2, plot.width() - 4, 16),
			           Qt::AlignRight | Qt::AlignVCenter, x_label_);
		}
	}

	QImage img_;

private:
	QString title_;
	QString x_label_;
	double r0_ = 0.0;
	double r1_ = 1.0;
	double x0_ = 0.0;
	double x1_ = 1.0;
	bool x_ticks_ = false;
};

class Waterfall : public ImagePlot {
public:
	Waterfall() : ImagePlot("range (m) vs time  -  newest at right") {}

	void rebuild(const std::deque<std::vector<float>> &cols, float vmax) {
		if (cols.empty() || cols.back().empty()) {
			img_ = QImage();
			return;
		}
		const int w = static_cast<int>(cols.size());
		const int h = static_cast<int>(cols.back().size());
		if (img_.width() != w || img_.height() != h) {
			img_ = QImage(w, h, QImage::Format_RGB32);
		}
		const float inv = vmax > 0.0f ? 1.0f / vmax : 1.0f;
		for (int x = 0; x < w; x++) {
			const auto &col = cols[static_cast<std::size_t>(x)];
			for (int y = 0; y < h && y < static_cast<int>(col.size()); y++) {
				img_.setPixel(x, h - 1 - y,
				              colormap(std::sqrt(col[static_cast<std::size_t>(y)] * inv)));
			}
		}
	}
};

class DopplerMap : public ImagePlot {
public:
	DopplerMap() : ImagePlot("range (m) vs velocity") {}

	void rebuild(const std::vector<float> &d, std::size_t bins, std::size_t pts, float vmax) {
		if (bins == 0 || pts == 0 || d.size() < bins * pts) {
			img_ = QImage();
			return;
		}
		const int w = static_cast<int>(bins);
		const int h = static_cast<int>(pts);
		if (img_.width() != w || img_.height() != h) {
			img_ = QImage(w, h, QImage::Format_RGB32);
		}
		const float inv = vmax > 0.0f ? 1.0f / vmax : 1.0f;
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				const float v = d[static_cast<std::size_t>(y) * bins + static_cast<std::size_t>(x)];
				img_.setPixel(x, h - 1 - y, colormap(std::sqrt(v * inv)));
			}
		}
	}
};

// QWidget with a pluggable key handler, so no Q_OBJECT is needed anywhere.
class KeyWindow : public QWidget {
public:
	explicit KeyWindow(std::function<void(int)> handler) : handler_(std::move(handler)) {
		setFocusPolicy(Qt::StrongFocus);
	}

protected:
	void keyPressEvent(QKeyEvent *e) override {
		if (handler_) {
			handler_(e->key());
		}
		QWidget::keyPressEvent(e);
	}

private:
	std::function<void(int)> handler_;
};

void usage(const char *argv0) {
	std::fprintf(stderr,
	             "usage: %s PORT_OR_FILE_OR_HOST[:PORT] [--bg ema|sweep|none] [--bg-alpha F] [--bin N]\n"
	             "          [--amp-max V] [--autoscale] [--save FILE]\n",
	             argv0);
}

}  // namespace

int main(int argc, char **argv) {
	QApplication app(argc, argv);

	if (argc < 2) {
		usage(argv[0]);
		return 1;
	}

	Options opt;
	opt.port = argv[1];

	for (int i = 2; i < argc; i++) {
		const std::string arg = argv[i];
		auto next = [&]() -> std::string {
			if (i + 1 >= argc) {
				usage(argv[0]);
				std::exit(1);
			}
			return argv[++i];
		};

		if (arg == "--bg") {
			const std::string v = next();
			if (v == "ema") {
				opt.bg = Bg::kEma;
			} else if (v == "sweep") {
				opt.bg = Bg::kSweep;
			} else if (v == "none") {
				opt.bg = Bg::kNone;
			} else {
				usage(argv[0]);
				return 1;
			}
		} else if (arg == "--bg-alpha") {
			opt.bg_alpha = std::stof(next());
		} else if (arg == "--bin") {
			opt.fixed_bin = std::stoi(next());
		} else if (arg == "--amp-max") {
			opt.amp_max = std::stod(next());
		} else if (arg == "--autoscale") {
			opt.autoscale = true;
		} else if (arg == "--save") {
			opt.save_path = next();
		} else {
			usage(argv[0]);
			return 1;
		}
	}

	Shared shared;
	std::atomic<bool> running(true);
	std::thread reader(reader_loop, opt, &shared, &running);

	double amp_max = opt.amp_max;

	auto *amp_plot = new LinePlot("amplitude vs range");
	auto *waterfall = new Waterfall();
	auto *doppler_map = new DopplerMap();
	auto *phase_time = new LinePlot("unwrapped phase at tracked bin (rad) vs time");
	auto *status = new QLabel("waiting for frames...");

	KeyWindow window([&](int key) {
		switch (key) {
		case Qt::Key_A:
			amp_plot->setAutoscale(!amp_plot->autoscale());
			break;
		case Qt::Key_Up:
			amp_max *= 1.5;
			amp_plot->setFixedY(0.0, amp_max);
			break;
		case Qt::Key_Down:
			amp_max = std::max(10.0, amp_max / 1.5);
			amp_plot->setFixedY(0.0, amp_max);
			break;
		case Qt::Key_R: {
			std::lock_guard<std::mutex> lk(shared.m);
			shared.reset_scales = true;
			break;
		}
		default:
			break;
		}
	});

	window.setWindowTitle("A121 Sparse IQ");
	window.setStyleSheet("background-color: #18181c;");
	auto *layout = new QVBoxLayout(&window);
	layout->setContentsMargins(6, 6, 6, 6);
	layout->setSpacing(4);

	amp_plot->setFixedY(0.0, amp_max);
	amp_plot->setAutoscale(opt.autoscale);
	phase_time->setAutoscale(true);

	layout->addWidget(amp_plot, 2);
	layout->addWidget(waterfall, 3);
	layout->addWidget(doppler_map, 3);
	layout->addWidget(phase_time, 2);
	layout->addWidget(status, 0);
	status->setStyleSheet("color: #c8c8d2; font-family: monospace; font-size: 11px;");
	window.resize(980, 900);
	window.show();

	auto raw_amp = std::make_shared<std::vector<float>>();
	auto proc_amp = std::make_shared<std::vector<float>>();
	auto phase_hist = std::make_shared<std::vector<float>>();

	std::uint64_t last_seq = 0;

	QTimer timer;
	QObject::connect(&timer, &QTimer::timeout, [&]() {
		FrameHeader h{};
		std::size_t peak = 0;
		std::size_t bin = 0;
		std::size_t dbins = 0;
		double fps = 0.0;
		std::uint64_t gaps = 0;
		std::uint64_t resyncs = 0;
		std::uint64_t seq = 0;
		float wmax = 1.0f;
		float dmax = 1.0f;
		bool have = false;
		std::string msg;
		std::deque<std::vector<float>> cols;
		std::vector<float> doppler;

		{
			std::lock_guard<std::mutex> lk(shared.m);
			seq = shared.seq;
			have = shared.have_data;
			msg = shared.status;
			if (have && seq != last_seq) {
				h = shared.header;
				*raw_amp = shared.raw_amp;
				*proc_amp = shared.proc_amp;
				phase_hist->assign(shared.phase_hist.begin(), shared.phase_hist.end());
				cols = shared.waterfall;
				doppler = shared.doppler;
				dbins = shared.doppler_bins;
				wmax = shared.waterfall_max;
				dmax = shared.doppler_max;
				peak = shared.peak;
				bin = shared.tracked_bin;
				fps = shared.fps;
				gaps = shared.gaps;
				resyncs = shared.resyncs;
			}
		}

		if (!msg.empty()) {
			status->setText(QString::fromStdString(msg));
			return;
		}
		if (!have || seq == last_seq) {
			return;
		}
		last_seq = seq;

		const double r0 = h.start_point * kPointSpacingM;
		const double r1 = (h.start_point + (h.num_points - 1) * h.step_length) * kPointSpacingM;

		amp_plot->configure(r0, r1);
		amp_plot->setSeries({
		    Series{raw_amp.get(), kSeriesB, Qt::DashLine},
		    Series{proc_amp.get(), kSeriesA, Qt::SolidLine},
		});

		phase_time->configure(0.0, static_cast<double>(phase_hist->size()));
		phase_time->setSeries({Series{phase_hist.get(), kSeriesA, Qt::SolidLine}});

		const double peak_m = (h.start_point + peak * h.step_length) * kPointSpacingM;
		const double bin_m = (h.start_point + bin * h.step_length) * kPointSpacingM;
		amp_plot->setAnnotation(QString("peak %1 m   y-max %2 %3")
		                            .arg(peak_m, 0, 'f', 3)
		                            .arg(amp_max, 0, 'f', 0)
		                            .arg(amp_plot->autoscale() ? "(auto)" : "(fixed)"));
		phase_time->setAnnotation(QString("bin %1 (%2 m)").arg(bin).arg(bin_m, 0, 'f', 3));

		waterfall->setRange(r0, r1);
		waterfall->rebuild(cols, wmax);

		doppler_map->setRange(r0, r1);
		if (h.sweep_rate_hz > 0) {
			const double v_max = kWavelengthM * h.sweep_rate_hz / 4.0;
			doppler_map->setXAxis("velocity (m/s)", -v_max, v_max, true);
		} else {
			doppler_map->setXAxis("doppler bin (sweep rate unknown)", 0.0,
			                      static_cast<double>(dbins), false);
		}
		doppler_map->rebuild(doppler, dbins, h.num_points, dmax);

		status->setText(QString("%1 fps  %2 Mbit/s  %3x%4  sweep %5 Hz  peak %6 m  "
		                        "gaps %7  resyncs %8   [a]uto [up/down] scale [r]eset")
		                    .arg(fps, 0, 'f', 1)
		                    .arg(fps * h.payload_bytes * 8.0 / 1e6, 0, 'f', 2)
		                    .arg(h.sweeps_per_frame)
		                    .arg(h.num_points)
		                    .arg(h.sweep_rate_hz)
		                    .arg(peak_m, 0, 'f', 3)
		                    .arg(gaps)
		                    .arg(resyncs));

		amp_plot->QWidget::update();
		waterfall->QWidget::update();
		doppler_map->QWidget::update();
		phase_time->QWidget::update();
	});
	timer.start(33);

	QObject::connect(&app, &QApplication::aboutToQuit, [&]() { running.store(false); });

	const int rc = app.exec();
	running.store(false);
	if (reader.joinable()) {
		reader.join();
	}
	return rc;
}
