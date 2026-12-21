#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <algorithm>
#include <deque>
#include <optional>
#include <vector>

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

	std::string extractBetween(std::string const& s, std::string_view start, std::string_view end) {
		auto p = s.find(start);
		if (p == std::string::npos) return {};
		p += start.size();
		auto e = s.find(end, p);
		if (e == std::string::npos) return {};
		return s.substr(p, e - p);
	}

	// Strings pulled out of YouTube's page source are JSON-escaped (\u003d etc.).
	std::string unescapeJson(std::string const& s) {
		std::string out;
		for (size_t i = 0; i < s.size(); ++i) {
			if (s[i] == '\\' && i + 1 < s.size()) {
				char n = s[i + 1];
				if (n == 'u' && i + 5 < s.size()) {
					try {
						auto cp = std::stoi(s.substr(i + 2, 4), nullptr, 16);
						if (cp < 128) out += static_cast<char>(cp);
					} catch (...) {}
					i += 5;
					continue;
				}
				if (n == '/' || n == '\\' || n == '"') {
					out += n;
					++i;
					continue;
				}
			}
			out += s[i];
		}
		return out;
	}

	std::string jsonEscape(std::string const& s) {
		std::string out;
		for (char c : s) {
			if (c == '"' || c == '\\') out += '\\';
			out += c;
		}
		return out;
	}

	constexpr char const* kUserAgent =
		"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0 Safari/537.36";
}

class ChatOverlay : public CCNode {
protected:
	async::TaskHolder<web::WebResponse> m_task;

	std::deque<std::string> m_lines;   // lines currently on screen
	std::deque<std::string> m_pending; // received, waiting to be shown one at a time
	std::string m_status;
	std::string m_sig;

	// official API mode
	std::string m_chatId;
	std::string m_pageToken;

	// no-key mode
	std::string m_continuation;
	std::string m_ytKey;
	std::string m_ytVersion;

	bool m_busy = false;
	float m_wait = 0.f;
	float m_release = 0.f;
	float m_interval = 0.5f;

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

	// New messages are queued and shown one at a time. Each stays on screen
	// (no timer) until the next one pushes it up.
	void enqueue(std::vector<std::string> fresh) {
		for (auto& l : fresh) m_pending.push_back(std::move(l));
		while (m_pending.size() > 60) m_pending.pop_front();
		if (!m_pending.empty()) {
			m_interval = std::clamp(m_wait / static_cast<float>(m_pending.size()), 0.15f, 2.0f);
		}
	}

	web::WebRequest baseRequest() {
		web::WebRequest req;
		req.userAgent(kUserAgent);
		req.header("Cookie", "CONSENT=YES+1");
		req.header("Accept-Language", "en-US,en;q=0.9");
		return req;
	}

	// ---------- Official API mode (needs a key) ----------

	std::optional<matjson::Value> parse(web::WebResponse& res) {
		auto json = res.json();
		if (res.code() < 200 || res.code() >= 300) {
			std::string msg = fmt::format("YouTube chat: HTTP {}", res.code());
			if (json.isOk()) {
				auto v = json.unwrap();
				auto m = v["error"]["message"].asString();
				if (m.isOk()) msg += ": " + m.unwrap();
			}
			m_chatId.clear();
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

			std::vector<std::string> fresh;
			if (auto items = (*json)["items"].asArray(); items.isOk()) {
				for (auto item : items.unwrap()) {
					auto text = item["snippet"]["displayMessage"].asString().unwrapOr("");
					if (text.empty()) continue;
					auto author = item["authorDetails"]["displayName"].asString().unwrapOr("?");
					fresh.push_back(asciiOnly(author + ": " + text));
				}
			}
			m_pageToken = (*json)["nextPageToken"].asString().unwrapOr("");

			auto pollMs = (*json)["pollingIntervalMillis"].asInt().unwrapOr(10000);
			auto minPoll = static_cast<float>(Mod::get()->getSettingValue<double>("min-poll"));
			m_wait = std::max(static_cast<float>(pollMs) / 1000.f, minPoll);

			this->enqueue(std::move(fresh));
			m_status.clear();
			this->rebuild();
		});
	}

	// ---------- No-key mode (reads the public chat page; unofficial) ----------

	void fetchPage(std::string const& vid) {
		auto url = fmt::format("https://www.youtube.com/live_chat?is_popout=1&v={}", vid);
		m_task.spawn(this->baseRequest().get(url), [this](web::WebResponse res) {
			m_busy = false;
			if (res.code() < 200 || res.code() >= 300) {
				this->fail(fmt::format("YouTube chat: HTTP {}", res.code()), 30.f);
				return;
			}
			auto html = res.string().unwrapOr("");
			auto apiKey = extractBetween(html, "\"INNERTUBE_API_KEY\":\"", "\"");
			auto version = extractBetween(html, "\"clientVersion\":\"", "\"");
			auto cont = extractBetween(html, "\"continuation\":\"", "\"");
			if (apiKey.empty() || cont.empty()) {
				this->fail("YouTube chat: can't find chat (stream not live, or YouTube changed)", 30.f);
				return;
			}
			m_ytKey = apiKey;
			m_ytVersion = version.empty() ? "2.20240101.00.00" : version;
			m_continuation = unescapeJson(cont);
			m_wait = 0.f;
			this->setStatus("");
		});
	}

	void fetchChatNoKey() {
		auto url = fmt::format(
			"https://www.youtube.com/youtubei/v1/live_chat/get_live_chat?key={}&prettyPrint=false",
			m_ytKey
		);
		auto body = fmt::format(
			R"({{"context":{{"client":{{"clientName":"WEB","clientVersion":"{}","hl":"en"}}}},"continuation":"{}"}})",
			m_ytVersion, jsonEscape(m_continuation)
		);
		auto req = this->baseRequest();
		req.header("Content-Type", "application/json");
		req.bodyString(body);

		m_task.spawn(req.post(url), [this](web::WebResponse res) {
			m_busy = false;
			if (res.code() < 200 || res.code() >= 300) {
				m_continuation.clear(); // re-open the chat page next time
				this->fail(fmt::format("YouTube chat: HTTP {}", res.code()), 15.f);
				return;
			}
			auto parsed = res.json();
			if (parsed.isErr()) {
				m_continuation.clear();
				this->fail("YouTube chat: bad response", 15.f);
				return;
			}
			auto root = parsed.unwrap();
			auto lc = root["continuationContents"]["liveChatContinuation"];
			if (!lc.isObject()) {
				m_continuation.clear();
				this->fail("YouTube chat: stream ended or chat unavailable", 30.f);
				return;
			}

			std::vector<std::string> fresh;
			if (auto actions = lc["actions"].asArray(); actions.isOk()) {
				for (auto action : actions.unwrap()) {
					auto item = action["addChatItemAction"]["item"]["liveChatTextMessageRenderer"];
					if (!item.isObject()) continue;
					auto author = item["authorName"]["simpleText"].asString().unwrapOr("?");
					std::string text;
					if (auto runs = item["message"]["runs"].asArray(); runs.isOk()) {
						for (auto run : runs.unwrap()) {
							if (auto t = run["text"].asString(); t.isOk()) text += t.unwrap();
						}
					}
					text = asciiOnly(text);
					if (trim(text).empty()) continue;
					fresh.push_back(asciiOnly(author) + ": " + text);
				}
			}

			std::string next;
			int64_t timeoutMs = 5000;
			if (auto conts = lc["continuations"].asArray(); conts.isOk() && !conts.unwrap().empty()) {
				auto c = conts.unwrap()[0];
				for (std::string_view k : {"invalidationContinuationData", "timedContinuationData", "reloadContinuationData"}) {
					if (c.contains(k)) {
						auto d = c[k];
						next = d["continuation"].asString().unwrapOr("");
						timeoutMs = d["timeoutMs"].asInt().unwrapOr(5000);
						break;
					}
				}
			}
			if (next.empty()) {
				m_continuation.clear();
				this->fail("YouTube chat: stream ended or chat unavailable", 30.f);
				return;
			}
			m_continuation = next;

			auto minPoll = static_cast<float>(Mod::get()->getSettingValue<double>("min-poll"));
			m_wait = std::max(static_cast<float>(timeoutMs) / 1000.f, minPoll);

			this->enqueue(std::move(fresh));
			m_status.clear();
			this->rebuild();
		});
	}

	// ---------- Main loop ----------

	void update(float dt) override {
		auto mod = Mod::get();
		bool enabled = mod->getSettingValue<bool>("enabled");
		this->setVisible(enabled);
		if (!enabled) return;

		// Show queued messages one at a time.
		if (!m_pending.empty()) {
			m_release -= dt;
			if (m_release <= 0.f) {
				m_lines.push_back(std::move(m_pending.front()));
				m_pending.pop_front();
				m_release = m_interval;
				this->rebuild();
			}
		}

		auto key = trim(mod->getSettingValue<std::string>("api-key"));
		auto vid = extractVideoId(mod->getSettingValue<std::string>("video"));
		if (vid.empty()) {
			if (m_status.empty()) this->setStatus("YouTube chat: set the stream URL in mod settings");
			return;
		}

		// Settings changed -> start over.
		auto sig = key + "|" + vid;
		if (sig != m_sig) {
			m_sig = sig;
			m_task.cancel();
			m_busy = false;
			m_chatId.clear();
			m_pageToken.clear();
			m_continuation.clear();
			m_ytKey.clear();
			m_lines.clear();
			m_pending.clear();
			m_wait = 0.f;
			this->setStatus("YouTube chat: connecting...");
		}

		m_wait -= dt;
		if (m_busy || m_wait > 0.f) return;
		m_busy = true;

		if (!key.empty()) {
			if (m_chatId.empty()) this->fetchChatId(key, vid);
			else this->fetchMessages(key);
		} else {
			if (m_continuation.empty()) this->fetchPage(vid);
			else this->fetchChatNoKey();
		}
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

// "Chat" button on the pause screen that opens this mod's settings without leaving the level.
class $modify(YTPauseLayer, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();

		auto winSize = CCDirector::get()->getWinSize();
		auto btn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Chat"),
			this,
			menu_selector(YTPauseLayer::onYTChatSettings)
		);
		auto menu = CCMenu::create();
		menu->addChild(btn);
		menu->setPosition({winSize.width - 45.f, 25.f});
		this->addChild(menu);
	}

	void onYTChatSettings(CCObject*) {
		openSettingsPopup(Mod::get(), false);
	}
};
