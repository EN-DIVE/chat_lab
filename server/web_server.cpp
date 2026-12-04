// web_server.cpp
// 第八步：新增 GET /api/events（SSE）把“拉消息”改成“推消息”。
//
// 运行：./web_server [端口] [静态目录]     默认 8080 web
// 约定：从仓库根目录启动，web 目录是相对路径
#include "protocol.h"  // 复用 chat::sendAll

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/sha.h> //SHA-256
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint> //消息id用uint64_t
#include <cstring>
#include <ctime>
#include <deque>   //消息环形缓冲，双向队列（头尾增删都快）
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp> //JSON 序列化/解析
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

// ==================== 常量与日志 ====================

constexpr std::size_t kMaxHead = 16 * 1024;// 请求头上限 16KB，防止有人一直发头不发送`\r\n\r\n`结束头部，把内存撑爆(k-const常量)
constexpr std::size_t kMaxBody = 64 * 1024; //请求体上限 64KB，超过回 413

std::mutex g_log_mu;//全局日志锁

std::string nowStamp() { //HH:MM:SS时间戳
    std::time_t t = std::time(nullptr); //单位s
    std::tm tm{};
    localtime_r(&t, &tm);//本地时区时间填入tm结构体
    char buf[16];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);//格式化时分秒
    return buf;
}

void logMsg(const std::string& msg) { //日志打印函数 带锁
    std::lock_guard<std::mutex> lk(g_log_mu);
    std::cout << "[" << nowStamp() << "] " << msg << "\n" << std::flush;
}

// ==================== HTTP 报文解析 ====================

//http请求报文，分成不同的部分储存
struct Request {
    //请求行
    std::string method;   // GET / POST ...
    std::string path;     // 不含查询串，例如 /index.html
    std::string query;    // ? 后面的查询串，例如 after=12
    std::string version;  // HTTP/1.1
    //请求头部
    std::map<std::string, std::string> headers;
    //body
    std::string body;     //请求体（GET 为空，POST 按 Content-Length 读）
};

// 读请求头：一直读到 "\r\n\r\n" 为止。
//GET client向server请求获得数据资源
bool readRequestHead(int fd, std::string& head) { //head传出参数，把头部取出到这个string里
    char buf[4096];
    while (head.find("\r\n\r\n") == std::string::npos) { //在已经收到的head里找结束标记，只要还没有找到头部结束标记，就继续循环收数据
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) continue;//信号中断了正在进行的阻塞等待，不算真正错误，重新recv就好
            logMsg(std::string("recv 失败: ") + std::strerror(errno));
            return false;
        }
        if (n == 0) return false; // 对端在发完请求头前就关了
        head.append(buf, static_cast<std::size_t>(n));//刚收到的追加到head后面
        if (head.size() > kMaxHead) { // 一直没有空行，按坏请求处理
            logMsg("请求头超过 " + std::to_string(kMaxHead) + " 字节，拒绝");
            return false;
        }
    }
    return true;
}

// 解析请求行：GET /index.html HTTP/1.1
bool parseRequestLine(const std::string& head, Request& req) {
    std::size_t eol = head.find("\r\n");//\r\n换行
    std::string line = head.substr(0, eol); // 第一行就是请求行

    std::size_t sp1 = line.find(' ');
    if (sp1 == std::string::npos) return false;
    std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return false;

    req.method = line.substr(0, sp1);//substr 起始位置 长度
    req.path = line.substr(sp1 + 1, sp2 - sp1 - 1);
    req.version = line.substr(sp2 + 1);
    return true;
}

//转小写
std::string toLower(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

//去掉字符串两端的空格和tab（Content-Length: 12 冒号后面有空格！）
std::string trim(const std::string& s) {
    std::size_t begin_ = s.find_first_not_of(" \t"); //集合匹配，从字符串开头往后找，找到第一个不是空格、不是 tab的字符的下标，存入begin_。
    if (begin_ == std::string::npos) return "";//全是空格
    std::size_t end_ = s.find_last_not_of(" \t");
    return s.substr(begin_, end_ - begin_ + 1);
}

// 根据key从查询串里取一个参数，例如queryParam("after=12&x=1", "after")` 返回 `"12"`
std::string queryParam(const std::string& query, const std::string& key) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        //这里不直接find(key)因为可能存在aaafter=1的情况也会被find到
        std::size_t amp = query.find('&', pos);
        std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);// 截取&前面这一组 key=value，如果找不到&（amp==npos），说明这是最后一组参数，一直截取到末尾
        std::size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == key) return pair.substr(eq + 1);//配对上了
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

// 读请求体：body 由 readRequestBody 按 Content-Length 单独读。
// 返回 0 成功；400 Content-Length 非法；411 POST 没有 Content-Length；413 body 超过上限；-1 连接出错。
int readRequestBody(int fd, const std::string& head, Request& req) {

    std::size_t end = head.find("\r\n\r\n"); //头部结束位置
    if (end == std::string::npos) return 400; // readRequestHead 已保证能找到

    std::size_t pos = head.find("\r\n"); // 先跳过请求行
    if (pos == std::string::npos) return 400;

    //头部除请求行外一行行扫，存进req.headers,key统一小写
    pos += 2;//跳过\r\n
    while (pos < end) {
        std::size_t eol = head.find("\r\n", pos);
        if (eol == std::string::npos || eol > end) {
            eol = end; //最后一行
        }
        std::string header = head.substr(pos, eol - pos);
        std::size_t colon = header.find(':');
        if (colon != std::string::npos) {
            std::string key = toLower(header.substr(0, colon));
            req.headers[key] = trim(header.substr(colon + 1));
        }
        pos = eol + 2;//下一行
    }


    std::size_t contentLength = 0; // 默认 0：没有 Content-Length 就是空 body
    auto it = req.headers.find("content-length");
    if (it != req.headers.end()) {
        try {
            contentLength = static_cast<std::size_t>(std::stoul(it->second));//string to unsigned long，字符串数字转成无符号整数
        } catch (...) {
            return 400; // 非数字
        }
    }

    if (contentLength > kMaxBody) return 413;

    // recv 读头时可能多读了 body 的前半截，这里要接着用
    req.body = head.substr(end + 4);
    if (req.body.size() > contentLength) req.body.resize(contentLength);//多余部分截断

    char buf[4096];
    while (req.body.size() < contentLength) { // 没读满就继续 recv，body 是二进制不能找结尾
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; // body 没读完对端就关了
        req.body.append(buf, static_cast<std::size_t>(n));
    }
    if (req.body.size() > contentLength) req.body.resize(contentLength);
    return 0;
}

// ==================== 响应与静态文件 ====================

// 封装http响应报文并发送
// 统一拼响应：状态行 + 头 + 空行 + body
// Step 1，先统一 Connection: close：一条连接只回一个响应，边界最简单
void sendResponse(int fd, int status, const std::string& reason,
                  const std::string& contentType, const std::string& body,
                  const std::string& extraHeaders = "") { //fd 客户端socket status状态码 reason状态文字
    std::string resp;
    resp += "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    resp += "Content-Type: " + contentType + "\r\n";
    resp += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    resp += "Cache-Control: no-store\r\n"; // 浏览器别缓存，后面轮询要拿新数据
    resp += "Connection: close\r\n";
    resp += extraHeaders;
    resp += "\r\n"; //空行
    resp += body;

    if (!chat::sendAll(fd, resp)) { // 和第一版一样：一次 send 可能写不完，调用sendall
        logMsg("发送响应失败，连接可能已断开");
    }
}

// 统一的 JSON 错误体，客户端只认 error.code / error.message
nlohmann::json errorBody(const std::string& code, const std::string& message) {
    return {{"error", {{"code", code}, {"message", message}}}}; //error是key，后面是key内的内容
}

// 发送JSON响应。dump() 会把中文按 UTF-8 原样输出并转义引号
void sendJson(int fd, int status, const std::string& reason,
              const nlohmann::json& body, const std::string& extraHeaders = "") {
    sendResponse(fd, status, reason, "application/json; charset=utf-8",
                 body.dump(), extraHeaders);//dump ：json 对象 → JSON 字符串
}

// 按扩展名给 Content-Type；浏览器靠它决定按 HTML 解析还是按脚本执行
// http响应头内的 content-type 就是MIME type。MIMEtype是HTTP传输时告诉对方数据类型的标签
std::string mimeType(const std::string& path) {
    std::size_t dot = path.rfind('.');
    std::string ext = (dot == std::string::npos) ? "" : toLower(path.substr(dot)); //转小写HTML和html都识别

    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".txt") return "text/plain; charset=utf-8";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".ico") return "image/x-icon";
    return "application/octet-stream";
}

// 从磁盘里把静态文件读进内存，从而发到响应报文里；文件不存在返回 false
bool readFile(const std::string& path, std::string& out) { //path 磁盘文件路径 out 传出参数
    std::ifstream in(path, std::ios::binary); //二进制模式打开
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());//前 指向文件开头；后 代表文件末尾EOF。 out.assign(起点迭代器, 终点迭代器)`读到字符赋值给out：
    return true;
}

// ==================== 用户与会话 ====================

// 用户表只存“盐 + 哈希”，不存明文密码
struct User {
    std::string salt; // 每个用户独立随机盐（十六进制）
    std::string hash; // SHA256(salt + ":" + password) 的十六进制（加salt后密码）
};

std::mutex g_auth_mu; //全局登录锁，保护 g_users 和 g_sessions（两把表共用一把锁，临界区都很短）
std::map<std::string, User> g_users;        //用户名 -> 盐+哈希密码
std::map<std::string, std::string> g_sessions; //token -> 用户名

//in 二进制字节-> out 十六进制字符串string。SHA256算出来是二进制，不方便存、不方便传输，转成 hex。
std::string toHex(const unsigned char* data, std::size_t len) {
    static const char* digits = "0123456789abcdef"; //digit数组
    std::string out;
    out.reserve(len * 2); //提前扩容，一个字节8bit，占两个十六进制字符 16*16=256
    for (std::size_t i = 0; i < len; ++i) {
        out += digits[data[i] >> 4]; //右移4位，拿到前一半4个bit->对应一个十六进制字符
        out += digits[data[i] & 0x0f]; //&与 0x0f是0000 1111，拿到后一半4bits
    }
    return out;
}

//out 16string；生成指定字节数的随机十六进制串
std::string randomHex(std::size_t bytes) {
    std::random_device rd;
    std::string out;
    out.reserve(bytes * 2);//同上，一个字节两位十六进制字符
    for (std::size_t i = 0; i < bytes; ++i) {
        unsigned char v = static_cast<unsigned char>(rd() & 0xff);//rd随机抽一个很大数字，0xff 1111 1111 只保留最后8位-1个字节
        out += toHex(&v, 1); //直接复用咱们刚才写好的toHex！
    }
    return out;
}


//in文本字符串，对于SHA256就是字节流 -> out 16string ；计算 SHA-256 的十六进制
std::string sha256Hex(const std::string& data) {
    unsigned char digest[SHA256_DIGEST_LENGTH]; //SHA256_DIGEST_LENGTH就是常量 32，SHA256 固定输出 32 字节，digest摘要（哈希结果数组），一个unsigned char 8bits
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);//二进制字节，data算完哈希之后，塞到digest数组里
    return toHex(digest, SHA256_DIGEST_LENGTH);
}

//in salt-16string & password-文本string -> out 16string；加盐哈希：salt 是每人不同的随机串，密码相同哈希也不同
std::string hashPassword(const std::string& salt, const std::string& password) {
    return sha256Hex(salt + ":" + password);
}

// 合法用户名：1~16 字节，不含空格、逗号、竖线和控制字符
bool validUsername(const std::string& name) {
    if (name.empty() || name.size() > 16) return false;
    for (unsigned char ch : name) {
        if (ch < 0x20 || ch == 0x7f) return false; //拒绝控制符
        if (ch == ' ' || ch == ',' || ch == '|') return false;
    }
    return true;
}

// 合法密码：不为空且长度小于64
bool validPassword(const std::string& password) {
    return !password.empty() && password.size() <= 64;
}

// 注册：成功返回空字符串，失败返回string错误码
std::string registerUser(const std::string& name, const std::string& password) {
    if (!validUsername(name)) return "BAD_USERNAME";
    if (!validPassword(password)) return "BAD_PASSWORD";

    std::lock_guard<std::mutex> lk(g_auth_mu);
    if (g_users.count(name) > 0) return "NAME_TAKEN"; //查重和插入在同一把锁里

    //成功注册流程，创建一个user结构体
    User u;
    u.salt = randomHex(8); //随机生成 8 字节盐
    u.hash = hashPassword(u.salt, password); //哈希加盐密码
    g_users[name] = u;
    return "";
}

// 登录：成功生成 token 并写入会话表
bool loginUser(const std::string& name, const std::string& password, std::string& token) {
    std::lock_guard<std::mutex> lk(g_auth_mu);
    auto it = g_users.find(name);
    if (it == g_users.end()) return false; //找不到用户名，未注册
    if (hashPassword(it->second.salt, password) != it->second.hash) return false; //哈希不一致

    token = randomHex(16); //随机生成 16 字节token（16string，32个16进制字符）
    g_sessions[token] = name;
    return true;
}

// 登出：只删这一个 token，不影响同一用户其它会话
void logoutUser(const std::string& token) {
    std::lock_guard<std::mutex> lk(g_auth_mu);
    g_sessions.erase(token);
}

//输入token（16string），输出用户名；无效 token 返回空串
std::string userByToken(const std::string& token) {
    if (token.empty()) return "";
    std::lock_guard<std::mutex> lk(g_auth_mu);
    auto it = g_sessions.find(token);
    return it == g_sessions.end() ? "" : it->second;
}

// ==================== 消息存储 ====================

//消息结构体：一条消息的完整记录（内存环形缓冲）
struct Message {
    std::uint64_t id;   //递增编号，客户端用它做增量拉取；uint64_t 可跨平台无符号int
    std::string from;   //发送者（服务端从 token 推出，不信请求体）
    std::string to;     //收件人；空串 = 群聊
    std::string text;   //内容
    std::uint64_t ts;   //发送时间（秒级时间戳）
};

constexpr std::size_t kMaxMessages = 200; //只保留最近 200 条
std::mutex g_msg_mu;                      //全局信息锁，保护 g_messages 和 g_next_msg_id
std::condition_variable g_msg_cv;         //条件变量 新消息到来时叫醒所有SSE线程。没有唤醒就睡眠态，释放锁
std::deque<Message> g_messages;           //deque：双向，不用vector是因为vector删除第一位后面所有都要往前移开销大
std::uint64_t g_next_msg_id = 1;          //下一条消息的编号

//这条消息对我可见吗（群聊所有人；私聊只有发送者/接收者）
bool visibleTo(const Message& m, const std::string& me) {
    return m.to.empty() || m.from == me || m.to == me;//true可见 false不可见
}

//前提：调用这个函数必须持有g_msg_mu；把id>last（游标）且可见的消息拷进batch（输出容器，要返回给前端的消息），并推进last
void collectMessages(std::uint64_t& last, const std::string& me, std::vector<Message>& batch) {
    for (const auto& m : g_messages) {
        if (m.id <= last) continue;
        last = m.id; //不可见的消息也推进游标
        if (!visibleTo(m, me)) continue;
        batch.push_back(m);
    }
}

// ==================== 鉴权与请求辅助 ====================

// 从http请求头中Authorization: Bearer xxx 里取 token
std::string bearerToken(const Request& req) {
    auto it = req.headers.find("authorization");
    if (it == req.headers.end()) return "";
    const std::string& value = it->second;
    if (value.find("Bearer ") != 0) return ""; //格式不对就当没带
    return trim(value.substr(7));
}

//在请求报文里找token
std::string tokenFromRequest(const Request& req) {
    std::string token = bearerToken(req);//常规请求，放在header authorization
    if (!token.empty()) return token;
    return queryParam(req.query, "token");//SSE eventSource不能自定义头部，所以只能放在URL查询串query里传过来
}


// 解析注册/登录的请求体 POST JSON，取username和password。0 成功；1 不是合法 JSON；2 缺少字符串字段
int parseCredentials(const Request& req, std::string& name, std::string& password) {
    nlohmann::json in;
    try {
        in = nlohmann::json::parse(req.body); //parse 收到的string->json对象，存入in
    } catch (const std::exception&) {
        return 1;
    }
    if (!in.is_object()) return 2; //is_object，判断这个json是不是大括号包起来的键值对对象
    if (!in.contains("username") || !in.contains("password")) return 2;
    if (!in["username"].is_string() || !in["password"].is_string()) return 2;
    name = in["username"].get<std::string>();
    password = in["password"].get<std::string>();
    return 0;
}

// ==================== 业务接口 ====================

//处理注册
// POST /api/register {username,password}
void handleRegister(int fd, const Request& req) {
    std::string name, password;
    int r = parseCredentials(req, name, password); //解析json取username和password
    if (r == 1) {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_JSON", "请求体不是合法 JSON"));
        return;
    }
    if (r == 2) {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_REQUEST", "需要 username 和 password 字符串"));
        return;
    }

    //进行注册操作，如果有错误下面if，如果没有就会直接创建好name-user对
    std::string err = registerUser(name, password);
    if (err == "NAME_TAKEN") {
        sendJson(fd, 409, "Conflict", errorBody("NAME_TAKEN", "用户名已被占用"));
        return;
    }
    if (err == "BAD_USERNAME") {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_USERNAME", "用户名需 1~16 字节，不含空格、逗号、竖线和控制字符"));
        return;
    }
    if (err == "BAD_PASSWORD") {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_PASSWORD", "密码需 1~64 字节"));
        return;
    }

    logMsg("注册新用户 " + name);
    sendJson(fd, 200, "OK", {{"ok", true}, {"username", name}});
}

//处理登录
// POST /api/login {username,password}
void handleLoginApi(int fd, const Request& req) {
    std::string name, password;
    int r = parseCredentials(req, name, password);
    if (r == 1) {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_JSON", "请求体不是合法 JSON"));
        return;
    }
    if (r == 2) {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_REQUEST", "需要 username 和 password 字符串"));
        return;
    }

    std::string token;
    if (!loginUser(name, password, token)) { //用户不存在和密码错误；另外若成功，他会把随机生成的token填到token里
        sendJson(fd, 401, "Unauthorized", errorBody("INVALID_LOGIN", "用户名或密码错误"));
        return;
    }

    logMsg("用户登录 " + name);
    sendJson(fd, 200, "OK", {{"ok", true}, {"token", token}, {"username", name}});
}

//处理登出
// POST /api/logout（需要 Authorization）
void handleLogoutApi(int fd, const Request& req) {
    std::string token = bearerToken(req); //bearerToken：从http请求头中Authorization: Bearer xxx 里取 token
    if (userByToken(token).empty()) { //token查session表，查到name。
        sendJson(fd, 401, "Unauthorized", errorBody("NEED_LOGIN", "请先登录"));
        return;
    }
    logoutUser(token);
    sendJson(fd, 200, "OK", {{"ok", true}});
}

//处理个人信息查询
// GET /api/me（需要 Authorization）
void handleMe(int fd, const Request& req) {
    std::string name = userByToken(bearerToken(req));
    if (name.empty()) {
        sendJson(fd, 401, "Unauthorized", errorBody("NEED_LOGIN", "请先登录"));
        return;
    }
    sendJson(fd, 200, "OK", {{"username", name}});
}

// 处理在线用户列表 = session里出现过的用户名；一个用户开多个标签页也只显示一次
// GET /api/users
void handleUsers(int fd, const Request& req) {
    std::string me = userByToken(bearerToken(req)); //从header取得token，再查session表找到用户名string
    if (me.empty()) { //没带token或token失效
        sendJson(fd, 401, "Unauthorized", errorBody("NEED_LOGIN", "请先登录"));
        return;
    }

    std::set<std::string> names; //set：自动去重，并按字典序排好
    {
        std::lock_guard<std::mutex> lk(g_auth_mu); //读session要加锁
        for (const auto& u : g_sessions) names.insert(u.second); //u.second用户名，同一个用户名可以在好几个浏览器登录，不同token->可能对应很多条session，但是set去重，只会留下一条人名
    }

    nlohmann::json arr = nlohmann::json::array();//array json数组，新建空数组,用json数组返回给前端
    for (const auto& n : names) arr.push_back(n);
    sendJson(fd, 200, "OK", {{"users", arr}});//构建json对象 key-"users" value-arr
}

//处理发送消息：to为空 群聊，to非空 私聊
// POST /api/messages  {"text":"大家好"} 或 {"to":"bob","text":"只给你看"}
void handlePostMessage(int fd, const Request& req) {
    //先鉴权
    std::string me = userByToken(bearerToken(req));//从header解析出token，对照session找到用户名
    if (me.empty()) {
        sendJson(fd, 401, "Unauthorized", errorBody("NEED_LOGIN", "请先登录"));
        return;
    }

    //解析POST的body成json形式，找到text
    nlohmann::json in;
    try {
        in = nlohmann::json::parse(req.body);
    } catch (const std::exception&) {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_JSON", "请求体不是合法 JSON"));
        return;
    }
    if (!in.is_object() || !in.contains("text") || !in["text"].is_string()) {
        sendJson(fd, 400, "Bad Request", errorBody("BAD_REQUEST", "需要 text 字符串"));
        return;
    }

    //处理text不能为空、不能过长
    std::string text = in["text"].get<std::string>();
    if (text.empty()) {
        sendJson(fd, 400, "Bad Request", errorBody("EMPTY_MESSAGE", "消息不能为空"));
        return;
    }
    if (text.size() > 2000) {
        sendJson(fd, 400, "Bad Request", errorBody("MESSAGE_TOO_LONG", "消息最长 2000 字节"));
        return;
    }

    //可选的收件人 to；不填 / null / 空串 = 群聊
    std::string to;
    if (in.contains("to") && !in["to"].is_null()) {
        if (!in["to"].is_string()) {
            sendJson(fd, 400, "Bad Request", errorBody("BAD_REQUEST", "to 必须是字符串或不填"));
            return;
        }
        to = in["to"].get<std::string>();//拿到to(key)后面的value
    }
    if (!to.empty()) {
        if (!validUsername(to)) {
            sendJson(fd, 400, "Bad Request", errorBody("BAD_TARGET", "收件人用户名不合法"));
            return;
        }
        bool exists = false;//是否有这个用户，查找注册表g_users
        {
            std::lock_guard<std::mutex> lk(g_auth_mu);
            exists = g_users.count(to) > 0; //私聊只允许发给已注册用户
        }
        if (!exists) {
            sendJson(fd, 404, "Not Found", errorBody("NO_SUCH_USER", "收件人不存在"));
            return;
        }
    }

    //把消息放在g_message里储存
    std::uint64_t id = 0;
    std::uint64_t ts = 0;
    {
        std::lock_guard<std::mutex> lk(g_msg_mu); //改消息队列要加锁
        id = g_next_msg_id;
        g_next_msg_id++;
        ts = static_cast<std::uint64_t>(std::time(nullptr));
        g_messages.push_back(Message{id, me, to, text, ts});//g_messages是Message结构体的双向队列
        if (g_messages.size() > kMaxMessages) 
            g_messages.pop_front(); //超出上限丢最旧的
    }

    g_msg_cv.notify_all(); //叫醒所有SSE线程，让它们把新消息推出去

    //告诉发送者已经把消息放在g_message区了
    //to.empty 群聊 ；！私聊
    if (to.empty()) logMsg("群聊 " + me + ": " + text);
    else logMsg("私聊 " + me + " -> " + to + ": " + text);
    sendJson(fd, 200, "OK", {{"ok", true}, {"id", id}, {"ts", ts}, {"to", to}});
}

// GET /api/messages?after=12，拉after之后的新消息（群聊+与我相关的私聊）
// 说明：网页已改用 SSE；这个接口几乎不用。
void handleGetMessages(int fd, const Request& req) {
    //鉴权
    std::string me = userByToken(bearerToken(req));
    if (me.empty()) {
        sendJson(fd, 401, "Unauthorized", errorBody("NEED_LOGIN", "请先登录"));
        return;
    }

    //拿到after的值
    std::uint64_t after = 0;
    std::string a = queryParam(req.query, "after");//根据key从查询串？后面取参数
    if (!a.empty()) {
        try {
            after = std::stoull(a);
        } catch (...) {
            sendJson(fd, 400, "Bad Request", errorBody("BAD_REQUEST", "after 必须是数字"));
            return;
        }
    }

    //增量拉取逻辑，只拉取新增的msg
    nlohmann::json arr = nlohmann::json::array();//数组
    std::uint64_t next = after;//after是cli传来的参数
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);//取msg数据
        for (const auto& m : g_messages) {
            if (m.id <= after) continue; //只要增加的msg
            next = m.id; //即使这条看不见，游标也要前进，避免每轮重复扫描，减小开销
            //私聊只有sender和receiver能看到；群聊（to为空）所有人可见
            if (!m.to.empty() && m.from != me && m.to != me) continue;//是to消息，且不是我发也不是我收，就不用管这条消息了
            arr.push_back({{"id", m.id}, {"from", m.from}, {"to", m.to}, {"text", m.text}, {"ts", m.ts}});
        }
    }
    sendJson(fd, 200, "OK", {{"messages", arr}, {"next", next}});//// 返回messages数组，next=本次最新消息id，前端下一次轮询就带?after=next
}

// ==================== SSE 推送 ====================

// 发送SSE响应头。注意不能加 Content-Length，响应靠连接一直开着表示“还没结束”
bool sendSseHeaders(int fd) {
    const std::string head =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream; charset=utf-8\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "X-Accel-Buffering: no\r\n"
        "\r\n";
    return chat::sendAll(fd, head);
}

//把一条Message包装成SSE协议格式，发给浏览器，用来实时推送消息。
bool sendSseEvent(int fd, const Message& m) {
    nlohmann::json j = {{"id", m.id}, {"from", m.from}, {"to", m.to},
                        {"text", m.text}, {"ts", m.ts}};//message结构体转换为json对象
    std::string ev = "id: " + std::to_string(m.id) + "\n";//id: xxx代表这条事件的事件ID。断了重连浏览器通过Last-Event-ID会让server从这个ID之后发
    ev += "data: " + j.dump() + "\n\n";
    return chat::sendAll(fd, ev);
}

// GET /api/events?token=...&after=12
void handleEvents(int fd, const Request& req) {
    //鉴权
    std::string token = tokenFromRequest(req); //EventSource不能带Authorization头
    std::string me = userByToken(token);
    if (me.empty()) {
        sendJson(fd, 401, "Unauthorized", errorBody("NEED_LOGIN", "请先登录"));
        return;
    }

    //起点：查询串的after（写死=0），或浏览器重连时自动带的Last-Event-ID（取较大值）
    std::uint64_t last = 0;
    std::string a = queryParam(req.query, "after");//after在路径查询串里
    if (!a.empty()) {
        try { last = std::stoull(a); } catch (...) { last = 0; }
    }
    auto it = req.headers.find("last-event-id");
    if (it != req.headers.end()) {
        try { last = std::max(last, static_cast<std::uint64_t>(std::stoull(it->second))); } catch (...) {}
    }

    //返回SSE响应报文头部
    if (!sendSseHeaders(fd)) return;
    logMsg("SSE 连接: " + me);

    //先把断点之后的历史补完
    std::vector<Message> batch;//batch（一批；批量处理）。要发给前端的所有message
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        collectMessages(last, me, batch);//只把群聊和我相关私聊copy到batch
    }
    for (const auto& m : batch) {
        if (!sendSseEvent(fd, m)) { logMsg("SSE 断开: " + me); return; }//send消息
    }
    //历史补完标记：前端收到后开始把新消息算未读
    if (!chat::sendAll(fd, "event: ready\ndata: ok\n\n")) {
        logMsg("SSE 断开: " + me);
        return;
    }

    //之后有新消息就推，15秒没消息就发心跳
    while (true) {
        batch.clear();//先清空待发送区
        {
            std::unique_lock<std::mutex> lk(g_msg_mu);
            collectMessages(last, me, batch);//捞捞消息进batch+更新last
            if (batch.empty()) {
                g_msg_cv.wait_for(lk, std::chrono::seconds(15));//让cv等15秒，有消息唤醒or到15s就退出
            }
        }

        if (batch.empty()) {//说明是超时退出；如果来的是消息唤醒它会进入下一循环copy进batch
            if (userByToken(token).empty()) { //登出后让推送自己结束
                logMsg("SSE 登出断开: " + me);
                return;
            }
            if (!chat::sendAll(fd, ": ping\n\n")) {//：ping 注释ping，用于保活
                logMsg("SSE 断开: " + me);
                return;
            }
            continue;
        }

        for (const auto& m : batch) {
            if (!sendSseEvent(fd, m)) { logMsg("SSE 断开: " + me); return; }//发消息
        }
    }
}

// ==================== 路由 ====================

// /api 路由。路径已经去掉查询串，req.method 区分 GET/POST
void handleApi(int fd, const Request& req) {
    //功能性操作↓↓
    //注册
    if (req.path == "/api/register") {
        if (req.method != "POST") {
            sendJson(fd, 405, "Method Not Allowed",
                     errorBody("METHOD_NOT_ALLOWED", "该接口只支持 POST"), "Allow: POST\r\n");
            return;
        }
        handleRegister(fd, req);
        return;
    }

    //登录
    if (req.path == "/api/login") {
        if (req.method != "POST") {
            sendJson(fd, 405, "Method Not Allowed",
                     errorBody("METHOD_NOT_ALLOWED", "该接口只支持 POST"), "Allow: POST\r\n");
            return;
        }
        handleLoginApi(fd, req);
        return;
    }

    //登出
    if (req.path == "/api/logout") {
        if (req.method != "POST") {
            sendJson(fd, 405, "Method Not Allowed",
                     errorBody("METHOD_NOT_ALLOWED", "该接口只支持 POST"), "Allow: POST\r\n");
            return;
        }
        handleLogoutApi(fd, req);
        return;
    }

    //我是谁，返回用户名
    if (req.path == "/api/me") {
        if (req.method != "GET") {
            sendJson(fd, 405, "Method Not Allowed",
                     errorBody("METHOD_NOT_ALLOWED", "该接口只支持 GET"), "Allow: GET\r\n");
            return;
        }
        handleMe(fd, req);
        return;
    }

    //查询在线列表
    if (req.path == "/api/users") { 
        if (req.method != "GET") {
            sendJson(fd, 405, "Method Not Allowed",
                     errorBody("METHOD_NOT_ALLOWED", "该接口只支持 GET"), "Allow: GET\r\n");
            return;
        }
        handleUsers(fd, req);
        return;
    }

    //SSE 实时推送
    if (req.path == "/api/events") {
        if (req.method != "GET") {
            sendJson(fd, 405, "Method Not Allowed",
                     errorBody("METHOD_NOT_ALLOWED", "该接口只支持 GET"), "Allow: GET\r\n");
            return;
        }
        handleEvents(fd, req); //这里会一直循环，直到客户端断开
        return;
    }

    //消息 POST-发信息（群聊/私聊） GET-请求得到信息（保留给测试/兜底）
    if (req.path == "/api/messages") { 
        if (req.method == "POST") {
            handlePostMessage(fd, req);
            return;
        }
        if (req.method == "GET") {
            handleGetMessages(fd, req);
            return;
        }
        sendJson(fd, 405, "Method Not Allowed",
                 errorBody("METHOD_NOT_ALLOWED", "该接口只支持 GET 和 POST"), "Allow: GET, POST\r\n");
        return;
    }

    sendJson(fd, 404, "Not Found", errorBody("NOT_FOUND", "接口不存在"));
}

// ==================== 连接生命周期 ====================

// 处理一个连接：读头 -> 解析 -> 读 body -> 路由 -> 回响应 -> 关闭（在调用方关闭）
void handleConnection(int fd, const std::string& webRoot) { //webroot 静态文件根目录，默认是/web
    std::string head;
    //接收请求报文头部\r\n\r\n，把头部存入head
    if (!readRequestHead(fd, head)) return; // 还没读全，或对端已关
    //解析请求行
    Request req;
    if (!parseRequestLine(head, req)) {
        sendResponse(fd, 400, "Bad Request", "text/plain; charset=utf-8",
                     "400 请求行格式不对\n");
        return;
    }

    //请求行中路径分为干净路径path和查询串query
    std::size_t q = req.path.find('?');
    if (q != std::string::npos) {
        req.query = req.path.substr(q + 1);
        req.path = req.path.substr(0, q);
    }

    const bool isApi = req.path.find("/api/") == 0; //是否api接头

    //POST 的 body 在这里读完；顺带把头部分条收集进 req.headers（map）
    int bodyStatus = readRequestBody(fd, head, req); //返回0成功
    if (bodyStatus != 0) {
        if (isApi) { //接口请求统一回 JSON 错误，因为浏览器发了api过来就会用解析json的工具在那里等着，所以要发json回去
            if (bodyStatus == 413) {
                sendJson(fd, 413, "Payload Too Large", errorBody("BODY_TOO_LARGE", "请求体超过上限"));
            } else if (bodyStatus == 400) {
                sendJson(fd, 400, "Bad Request", errorBody("BAD_REQUEST", "Content-Length 不合法"));
            }
        } else { //静态资源请求保持纯文本错误
            if (bodyStatus == 413) {
                sendResponse(fd, 413, "Payload Too Large", "text/plain; charset=utf-8",
                             "413 请求体过大\n");
            } else if (bodyStatus == 400) {
                sendResponse(fd, 400, "Bad Request", "text/plain; charset=utf-8",
                             "400 请求头不合法\n");
            }
        }
        return;
    }

    logMsg(req.method + " " + req.path + " " + req.version +
           " body=" + std::to_string(req.body.size()) + "B");

    ///api 走 JSON 路由，其余回落到静态文件
    if (isApi) {
        handleApi(fd, req);
        return;
    }

    //处理文件请求
    if (req.method != "GET") { // 静态资源只支持 GET
        sendResponse(fd, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                     "405 静态资源只支持 GET\n", "Allow: GET\r\n");
        return;
    }

    std::string path = req.path;

    if (path == "/") path = "/index.html"; // /是服务器资源根目录，HTTP服务器约定，访问目录时，自动在这个目录里找默认主页（index.html），这样访问域名即可自动跳转主页

    // 防目录穿越：路径里出现 ..（上一级目录） 直接拒绝，避免 GET /../../etc/passwd
    if (path.find("..") != std::string::npos || path.find('\\') != std::string::npos) {
        sendResponse(fd, 400, "Bad Request", "text/plain; charset=utf-8",
                     "400 路径不合法\n");
        return;
    }
    if (path.empty() || path[0] != '/') {
        sendResponse(fd, 400, "Bad Request", "text/plain; charset=utf-8",
                     "400 路径必须以 / 开头\n");
        return;
    }

    std::string body;
    std::string filePath = webRoot + path; // 例如 web + /index.html
    if (!readFile(filePath, body)) {
        logMsg("静态文件不存在: " + filePath);
        sendResponse(fd, 404, "Not Found", "text/plain; charset=utf-8",
                     "404 找不到 " + path + "\n");
        return;
    }

    sendResponse(fd, 200, "OK", mimeType(path), body);
}

}  // namespace

// ==================== 入口 ====================

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN); // 对端断开时 send 会触发 SIGPIPE，默认动作是杀进程

    const int port = (argc > 1) ? std::stoi(argv[1]) : 8080; //指定port
    const std::string webRoot = (argc > 2) ? argv[2] : "web"; // 指定静态文件夹，默认静态目录web

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0); //监听 ipv4 TCP
    if (listen_fd < 0) {
        std::cerr << "socket: " << std::strerror(errno) << "\n";
        return 1;
    }
    int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)); //端口复用，服务端退出后，这个port可快速重启

    sockaddr_in addr{}; //监听地址结构体
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);//监听本机所有网卡（0.0.0.0），外部 / 本机都能连
    addr.sin_port = htons(port);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) { //bind！
        std::cerr << "bind: " << std::strerror(errno) << "（端口被占用？）\n";
        ::close(listen_fd);
        return 1;
    }
    if (::listen(listen_fd, 16) < 0) { //listen！监听态，16等待序列长度
        std::cerr << "listen: " << std::strerror(errno) << "\n";
        ::close(listen_fd);
        return 1;
    }
    logMsg("HTTP 服务已监听 0.0.0.0:" + std::to_string(port) +
           "，静态目录 " + webRoot + "（Ctrl-C 结束）");

    // 和第一版一样：每个连接一个线程，主线程只管继续 accept
    while (true) {
        sockaddr_in peer{}; //client地址ip port
        socklen_t peer_len = sizeof(peer);
        int conn_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len); //建立连接
        if (conn_fd < 0) {
            if (errno == EINTR) continue;
            logMsg(std::string("accept 失败: ") + std::strerror(errno));
            break;
        }

        char ip[INET_ADDRSTRLEN] = {0};
        ::inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        logMsg(std::string("新连接 ") + ip + ":" + std::to_string(ntohs(peer.sin_port)));//客户端二进制转换为字符串地址打印

        // 一个连接只处理一个请求，处理完由线程自己关 fd
        std::thread([conn_fd, webRoot] {
            handleConnection(conn_fd, webRoot);
            ::close(conn_fd);
        }).detach();
    }

    ::close(listen_fd);
    return 0;
}