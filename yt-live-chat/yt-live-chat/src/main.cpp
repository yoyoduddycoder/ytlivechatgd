#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <deque>
#include <optional>

using namespace geode::prelude;

namespace {
	std::string trim(std::string s) {
		auto notSpace = [](unsigned char c) { return !std::isspace(c); };
		s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
		s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
		return s;
	}

	// Accepts a full YouTube URL (watch / youtu.be / live / embed) or a bare video ID.
	std::string extractVideoId(std::string s) {
		s = trim(s);
		for (std::string_view key : {"v=", "youtu.be/", "/live/", "/embed/"}) {
			auto p = s.find(key);
			if (p != std::string::npos) {
				auto rest = s.substr(p + key.size());
				return rest.substr(0, rest.find_first_of("&?/#"));
			}
		}
		return s;
	}

	// The bundled bitmap font only has basic characters, so drop everything else (emoji etc.).
	std::string asciiOnly(std::string const& s) {
		std::string out;
		for (unsigned char c : s) {
			if (c >= 32 && c < 127) out += static_cast<char>(c);
			else if (c == '\n') out += ' ';
		}
		return out;
	}
}

class ChatOverlay : public CCNode {
protected:
	async::TaskHolder<web::WebResponse> m_task;
	std::deque<std::string> m_lines;
	std::string m_status;
	std::string m_sig;
	std::string m_chatId;
	std::string m_pageToken;
	bool m_busy = false;
	float m_wait = 0.f;

	bool init() {
		if (!CCNode::init()) return false;
		this->scheduleUpdate();
		return true;
	}

public:
	static ChatOverlay* create() {
		auto ret = new ChatOverlay();
		if (ret->init()) {
			ret->autorelease();
			return ret;
		}
		delete ret;
		return nullptr;
	}

	void setStatus(std::string msg) {
		m_status = std::move(msg);
		this->rebuild();
	}

	void fail(std::string msg, float waitSeconds) {
		m_wait = waitSeconds;
		this->setStatus(std::move(msg));
	}

	void rebuild() {
		this->removeAllChildren();

		auto mod = Mod::get();
		auto maxLines = static_cast<size_t>(mod->getSettingValue<int64_t>("max-lines"));
		auto scale = static_cast<float>(mod->getSettingValue<double>("scale"));
		auto opacity = static_cast<float>(mod->getSettingValue<double>("opacity"));
		auto maxWidth = CCDirector::get()->getWinSize().width * 0.4f;

		while (m_lines.size() > maxLines) m_lines.pop_front();

		float y = 8.f;
		auto addLabel = [&](std::string const& text, ccColor3B color) {
			auto label = CCLabelBMFont::create(text.c_str(), "chatFont.fnt");
			label->setAnchorPoint({0.f, 0.f});
			label->setScale(scale);
			label->limitLabelWidth(maxWidth, scale, 0.15f);
			label->setColor(color);
			label->setOpacity(static_cast<GLubyte>(opacity * 255.f));
			label->setPosition({8.f, y});
			this->addChild(label);
			y += label->getScaledContentSize().height + 2.f;
		};

		if (!m_status.empty()) addLabel(m_status, {255, 200, 80});
		for (auto it = m_lines.rbegin(); it != m_lines.rend(); ++it) {
			addLabel(*it, {255, 255, 255});
		}
	}

	std::optional<matjson::Value> parse(web::WebResponse& res) {
		auto json = res.json();
		if (res.code() < 200 || res.code() >= 300) {
			std::string msg = fmt::format("YouTube chat: HTTP {}", res.code());
			if (json.isOk()) {
				auto v = json.unwrap();
				auto m = v["error"]["message"].asString();
				if (m.isOk()) msg += ": " + m.unwrap();
			}
			m_chatId.clear(); // re-check whether the stream is still live next time
			this->fail(asciiOnly(msg), 30.f);
			return std::nullopt;
		}
		if (json.isErr()) {
			this->fail("YouTube chat: bad response", 30.f);
			return std::nullopt;
		}
		return json.unwrap();
	}

	void fetchChatId(std::string const& key, std::string const& vid) {
		auto url = fmt::format(
			"https://www.googleapis.com/youtube/v3/videos?part=liveStreamingDetails&id={}&key={}",
			vid, key
		);
		m_task.spawn(web::WebRequest().get(url), [this](web::WebResponse res) {
			m_busy = false;
			auto json = this->parse(res);
			if (!json) return;

			auto items = (*json)["items"].asArray();
			if (items.isErr() || items.unwrap().empty()) {
				this->fail("YouTube chat: video not found", 30.f);
				return;
			}
			auto first = items.unwrap()[0];
			auto id = first["liveStreamingDetails"]["activeLiveChatId"].asString().unwrapOr("");
			if (id.empty()) {
				this->fail("YouTube chat: stream isn't live or chat is off", 30.f);
				return;
			}
			m_chatId = id;
			m_pageToken.clear();
			m_wait = 0.f;
			this->setStatus("");
		});
	}

	void fetchMessages(std::string const& key) {
		auto url = fmt::format(
			"https://www.googleapis.com/youtube/v3/liveChat/messages?liveChatId={}&part=snippet,authorDetails&key={}",
			m_chatId, key
		);
		if (!m_pageToken.empty()) url += "&pageToken=" + m_pageToken;

		m_task.spawn(web::WebRequest().get(url), [this](web::WebResponse res) {
			m_busy = false;
			auto json = this->parse(res);
			if (!json) return;

			if (auto items = (*json)["items"].asArray(); items.isOk()) {
				for (auto item : items.unwrap()) {
					auto text = item["snippet"]["displayMessage"].asString().unwrapOr("");
					if (text.empty()) continue;
					auto author = item["authorDetails"]["displayName"].asString().unwrapOr("?");
					m_lines.push_back(asciiOnly(author + ": " + text));
				}
			}
			m_pageToken = (*json)["nextPageToken"].asString().unwrapOr("");

			auto pollMs = (*json)["pollingIntervalMillis"].asInt().unwrapOr(10000);
			auto minPoll = static_cast<float>(Mod::get()->getSettingValue<double>("min-poll"));
			m_wait = std::max(static_cast<float>(pollMs) / 1000.f, minPoll);

			m_status.clear();
			this->rebuild();
		});
	}

	void update(float dt) override {
		auto mod = Mod::get();
		bool enabled = mod->getSettingValue<bool>("enabled");
		this->setVisible(enabled);
		if (!enabled) return;

		auto key = trim(mod->getSettingValue<std::string>("api-key"));
		auto vid = extractVideoId(mod->getSettingValue<std::string>("video"));
		if (key.empty() || vid.empty()) {
			if (m_status.empty()) this->setStatus("YouTube chat: set API key + stream in mod settings");
			return;
		}

		// Credentials or stream changed -> start over.
		auto sig = key + "|" + vid;
		if (sig != m_sig) {
			m_sig = sig;
			m_task.cancel();
			m_busy = false;
			m_chatId.clear();
			m_pageToken.clear();
			m_lines.clear();
			m_wait = 0.f;
			this->setStatus("YouTube chat: connecting...");
		}

		m_wait -= dt;
		if (m_busy || m_wait > 0.f) return;
		m_busy = true;

		if (m_chatId.empty()) this->fetchChatId(key, vid);
		else this->fetchMessages(key);
	}
};

class $modify(YTMenuLayer, MenuLayer) {
	bool init() {
		if (!MenuLayer::init()) return false;

		static bool created = false;
		if (!created) {
			created = true;
			if (auto overlay = ChatOverlay::create()) {
				SceneManager::get()->keepAcrossScenes(overlay);
			}
		}
		return true;
	}
};
