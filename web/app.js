// app.js 12.12最终版
//
// 1. 注册/登录调用 /api/register、/api/login，token 存 localStorage；
// 2. 刷新页面时带 token 调 /api/me 恢复登录状态；
// 3. 登录后轮询每2秒拉一次 /api/users，在线用户以胶囊展示；登出/401 时停止。
// 4. 登录后建立 SSE(/api/events)，服务端推送新消息；消息先存本地，再按会话渲染。
// 5. 主页显示群聊、在线胶囊和私聊列表；点进去是会话页，点返回回主页。

// ==================== 1. 常量与全局状态 ====================

const TOKEN_KEY = "chat_lab_token"; // chat_lab_token--key，服务端给的token--value，这个直接存到localStorage里，这里取TOKEN_KEY作为chat_lab_token的别名
const GROUP_KEY = "";              // GROUP_KEY代表群聊会话；私聊会话的key就是对方用户名。

// 轮询相关状态
let myName = "";          // 当前登录的用户名，用来在列表里标“我”
let usersTimer = null;    // 定时器编号，setInterval 的句柄，登出时要 clear
let usersBusy = false;    // 上一轮请求还没回来时，跳过这一轮/api/users请求，避免请求堆积
let onlineUsers = [];     // 数组，存最近一次/api/users后端返回的在线用户名列表。
let usersLoaded = false;  // 是否已经拿到过在线列表；没拿到前统一按灰点显示

// 实时消息状态
let msgAfter = 0;          // 已经拿到的最大消息id
let msgStream = null;      // 指向一条SSE连接，连接不存在就是null
let priming = true;        // 历史消息阶段：不算未读（服务端补完历史会发 ready 事件）

const store = new Map();   // map结构，存所有会话。key-会话标识（群聊/对方名字），value-{ messages: [], unread: 0 }`
let currentKey = null;     // 标记当前正在看哪个会话。null=主页；GROUP_KEY=群聊；其它具体=私聊对象

const $ = (id) => document.getElementById(id);// 自定义查找函数，$("auth-box") = 去找页面上id="auth-box"的元素

// ==================== 2. 通用工具 ====================

function getToken() { 
    return localStorage.getItem(TOKEN_KEY) || ""; //没有就返回空字符串
}
function setToken(t) {
    if (t) 
        localStorage.setItem(TOKEN_KEY, t);
    else 
        localStorage.removeItem(TOKEN_KEY);//传空=登出，在仓库拿掉记录
}

// 与后端通信核心函数，统一请求：函数返回 { ok, status, data }；发+收
async function api(path, { method = "GET", body = null, auth = false } = {}) {//async 等待服务器回信，支持await function 工具函数 path 目标接口地址 method GET/POST 
    const headers = {};//{}表示header存的是对象的地址
    if (body !== null) headers["Content-Type"] = "application/json";//有body就要用json传
    if (auth) { //auth=true 代表这个请求需要身份，自动带上 Authorization: Bearer <token>
        const t = getToken();
        if (t) 
            headers["Authorization"] = "Bearer " + t;
    }

    let resp;//用来存服务器响应报文，是一个response对象
    try {
        resp = await fetch(path, { //fetch 发送请求报文，并且await服务器响应报文，把响应报文存到resp里
            method,
            headers,
            body: body === null ? undefined : JSON.stringify(body),//序列化 json对象变成字符串
        });
    } catch (e) { // 断网、服务没起来
        return { ok: false, status: 0, data: { error: { code: "NETWORK", message: "连不上服务端" } } };
    }

    let data = null;
    try { 
        data = await resp.json(); //json字符串转换成json对象，是需要时间的异步操作await
    } catch (e) { 
        data = null; // 响应不是 JSON 就当作空
    } 
    return { ok: resp.ok, status: resp.status, data }; //ok status，这些都是response类型的变量，是服务器传过来的状态码
}

// 服务端错误 -> 给用户看的中文
// 后端报错统一格式{"error":{"code":"xxx","message":"中文提示"}}
function errText(r) {
    if (r.data && r.data.error && r.data.error.message) //这些项都有，就直接输出服务端已经写好的中文报错提示
        return r.data.error.message;
    return "请求失败（HTTP " + r.status + "）";
}

//在msg框显示文字
function showMsg(text, ok = false) {
    const el = $("msg");//有一个id=msg的提示框，e1绑定这个框
    el.textContent = text || ""; 
    el.className = ok ? "msg ok" : "msg";//ok=true的时候，给它加上 ok 样式（绿色成功文字），默认红色错误。
}

//设置按钮繁忙：防止重复发很多请求给服务端，busy=true的时候，登录、注册、登出按钮禁用
function setBusy(busy) { 
    $("btn-login").disabled = busy;
    $("btn-register").disabled = busy;
    $("btn-logout").disabled = busy;
}

// 秒级时间戳 HH:MM:SS
function formatTime(ts) {
    if (!ts) return "";
    return new Date(ts * 1000).toLocaleTimeString("zh-CN", { hour12: false });//24h制
}

// 预览文字压成一行（换行会让列表行变高）
function oneLine(text) {
    return (text || "").replace(/\s+/g, " ");
}

// ==================== 3. 会话数据 ====================

// 取（或新建）一个会话
function conv(key) {
    let c = store.get(key);
    if (!c) {
        c = { messages: [], unread: 0 };
        store.set(key, c);
    }
    return c;
}

// 判断一条消息属于哪个会话：没有to--群聊；私聊：如果是我发的，会话对象是to；别人发给我的，会话对象是from。
function messageKey(m) {
    if (!m.to) return GROUP_KEY; //群聊
    return m.from === myName ? m.to : m.from;
}

// 分发消息：把服务端消息存进本地，再决定“追加到当前会话”还是“记未读”
function routeMessage(m) {
    const key = messageKey(m);
    const c = conv(key);
    c.messages.push(m);

    if (currentKey === key) { //正在看这个会话，直接追加
        const box = $("msg-list");
        box.appendChild(buildMessage(m));//div加到box里
        box.scrollTop = box.scrollHeight; //新消息出现时自动滚到底
    } else if (!priming) { //不在这个会话，累计未读；priming=true表示是首次登录加载所有历史消息，这个不算未读！
        c.unread += 1;
    }
}

// 构造一条消息的 DOM对象（群聊和私聊共用）：名字 + 时间 + 换行 + 正文
function buildMessage(m) {
    const div = document.createElement("div");
    div.className = "m" + (m.from === myName ? " mine" : ""); //自己的消息额外加mine类

    const who = document.createElement("span");//新建一个span对象，who指向它
    who.className = "who";//classname属性，相当于<span class="who"></span>，这样CSS.who就可以选中它
    who.textContent = (m.from === myName ? "我" : m.from) + ":";

    const time = document.createElement("span");
    time.className = "time";
    time.textContent = formatTime(m.ts);

    const text = document.createElement("span");
    text.className = "text";
    text.textContent = m.text; 

    div.appendChild(who);
    div.appendChild(time);
    div.appendChild(document.createElement("br"));
    div.appendChild(text);//发送者、时间、换行、文本放到div
    return div;
}

// ==================== 4. 主页渲染 ====================

// 小圆点：在线/离线（没拿到在线列表前一律灰点）
function dot(online) {
    const s = document.createElement("span");
    s.className = "dot " + (online ? "online" : "offline");
    return s;
}

// 设置未读角标
function setUnread(el, n) {
    if (n > 0) {
        el.textContent = n;
        el.hidden = false;
    } else {
        el.textContent = "0";
        el.hidden = true;
    }
}

// 渲染主页：群聊入口 + 在线胶囊 + 私聊列表
function renderHome() {
    renderGroupEntry();
    renderOnlineList();
    renderConversations();
}

// 群聊入口：预览、时间、未读（绿点在 HTML 里固定好了）
function renderGroupEntry() {
    const g = conv(GROUP_KEY);
    const last = g.messages[g.messages.length - 1];
    $("group-preview").textContent = last
        ? (last.from === myName ? "我: " : last.from + ": ") + oneLine(last.text)
        : "还没有群聊消息";
    $("group-time").textContent = last ? formatTime(last.ts) : "";
    setUnread($("group-unread"), g.unread);
}

// 在线用户：渲染胶囊按钮。dataset.name用来存用户名，点击的时候读取这个名字开启私聊
function renderOnlineList() {
    $("online-count").textContent = usersLoaded ? onlineUsers.length + " 人" : "…"; //人数含自己

    const box = $("online-list");
    box.textContent = ""; //先清空旧内容

    if (!usersLoaded) { //第一次还没拿到
        const span = document.createElement("span");
        span.className = "empty";
        span.textContent = "正在获取在线用户…";
        box.appendChild(span);
        return;
    }
    if (onlineUsers.length === 0) {
        const span = document.createElement("span");
        span.className = "empty";
        span.textContent = "暂无在线用户";
        box.appendChild(span);
        return;
    }
    for (const name of onlineUsers) {
        const chip = document.createElement("button");
        chip.type = "button";
        chip.className = "chip" + (name === myName ? " me" : ""); //自己的胶囊换色
        chip.dataset.name = name; //点胶囊时读这个名字进私聊
        chip.appendChild(dot(true));
        const span = document.createElement("span");
        span.textContent = name === myName ? name + "（我）" : name;
        chip.appendChild(span);
        box.appendChild(chip);
    }
}

// 私聊：取出所有私聊会话，按最后一条消息时间倒序排序（最新聊天放最上面），然后渲染。
function renderConversations() {
    const names = [];
    for (const k of store.keys()) {
        if (k !== GROUP_KEY) names.push(k);
    }
    names.sort((a, b) => {
        const ca = conv(a), cb = conv(b);
        const ta = ca.messages.length ? ca.messages[ca.messages.length - 1].ts : 0;
        const tb = cb.messages.length ? cb.messages[cb.messages.length - 1].ts : 0;
        if (tb !== ta) return tb - ta; //最近的在前
        return a.localeCompare(b, "zh-CN");
    });

    const box = $("conv-list");
    box.textContent = ""; //先清空旧列表，避免重复追加
    if (names.length === 0) {
        const span = document.createElement("span");
        span.className = "empty";
        span.textContent = "还没有私聊，点上方在线用户开始聊天吧！";
        box.appendChild(span);
        return;
    }
    for (const name of names) box.appendChild(buildConvRow(name));//把建好的行塞进列表
}

// 生成一行私聊会话：状态点+名字+消息预览+时间+未读
function buildConvRow(name) {
    const c = conv(name);
    const last = c.messages[c.messages.length - 1];

    const row = document.createElement("div");
    row.className = "item";
    row.dataset.key = name; //点击时读这个进入会话
    row.setAttribute("role", "button");
    row.tabIndex = 0;

    // 总是画点：没拿到在线列表前是灰点，拿到后按在线/离线变
    row.appendChild(dot(usersLoaded && onlineUsers.includes(name)));

    const main = document.createElement("div");
    main.className = "item-main";

    const top = document.createElement("div");
    top.className = "item-top";
    const nm = document.createElement("span");
    nm.className = "name";
    nm.textContent = name;
    const tm = document.createElement("span");
    tm.className = "time";
    tm.textContent = last ? formatTime(last.ts) : "";
    top.appendChild(nm);
    top.appendChild(tm);

    const pv = document.createElement("div");
    pv.className = "preview";
    pv.textContent = last
        ? (last.from === myName ? "我: " : last.from + ": ") + oneLine(last.text)
        : "点击开始私聊";

    main.appendChild(top);
    main.appendChild(pv);
    row.appendChild(main);

    const un = document.createElement("span");
    un.className = "unread";
    setUnread(un, c.unread);
    row.appendChild(un);

    return row;
}

// ==================== 5. 聊天会话页 ====================

// 会话页顶部状态：群聊显示人数，私聊显示小圆点+在线/离线
function updateChatStatus() {
    const dotEl = $("chat-dot");
    const textEl = $("chat-status-text");
    if (currentKey === null) {//currentKey=null主页面
        dotEl.hidden = false;
        dotEl.className = "dot offline";
        textEl.textContent = "";
        return;
    }
    if (currentKey === GROUP_KEY) { //群聊不画点，只显示人数
        dotEl.hidden = true;
        textEl.textContent = onlineUsers.length ? onlineUsers.length + " 人在线" : "";
        return;
    }
    dotEl.hidden = false;
    const on = usersLoaded && onlineUsers.includes(currentKey); //没拿到列表先按灰点显示
    dotEl.className = "dot " + (on ? "online" : "offline");
    textEl.textContent = usersLoaded ? (on ? "在线" : "离线") : "";
}

// 打开一个会话：群聊或某个人，清空未读、切换页面、渲染历史消息、光标定位到输入框。
function openChat(key) {
    currentKey = key;
    conv(key).unread = 0; //清空未读

    $("home-view").hidden = true;
    $("chat-view").hidden = false;
    $("chat-title").textContent = key === GROUP_KEY ? "群聊（所有人）" : "与 " + key + " 私聊";

    renderMessages();
    updateChatStatus();
    $("chat-input").value = "";
    $("chat-input").focus();
    renderHome(); //回到主页时未读角标已经清掉
}

// 重画当前会话的消息
function renderMessages() {
    const box = $("msg-list");
    box.textContent = "";
    if (currentKey === null) return;
    for (const m of conv(currentKey).messages) box.appendChild(buildMessage(m));
    box.scrollTop = box.scrollHeight;
}

// 返回主页
function backHome() {
    currentKey = null;
    $("chat-view").hidden = true;
    $("home-view").hidden = false;
    renderHome();
}

// ==================== 6. 在线列表轮询 ====================

// 更新在线列表
async function refreshUsers() {
    if (usersBusy) return; //上一轮还没回来（网络慢），跳过
    usersBusy = true; //请求开始，打开繁忙标记
    const r = await api("/api/users", { auth: true });
    usersBusy = false;//请求结束，关闭繁忙标记

    if (r.status === 401) { //token 失效：退回登录页，并停掉轮询
        setToken("");
        showLoggedOut();
        showMsg("登录已失效，请重新登录");
        return;
    }
    if (!r.ok || !r.data || !Array.isArray(r.data.users)) return; //有任何问题，这一轮跳过

    onlineUsers = r.data.users;//把user交给主页和会话页状态
    usersLoaded = true;
    renderHome();
    updateChatStatus();
}

// 开启在线列表轮询
function startUsersPolling() {
    stopUsersPolling(); //先关掉旧定时器，防止重复开定时器
    refreshUsers();     //先立刻拉一次，不用等 2 秒
    usersTimer = setInterval(refreshUsers, 2000);//setInterval定时器（函数，毫秒）
}

// 停止在线列表轮询
function stopUsersPolling() {
    if (usersTimer !== null) {
        clearInterval(usersTimer);//setInterval的配套关闭函数，传入之前拿到的 timer 编号，循环就停了
        usersTimer = null;
    }
}

// ==================== 7. SSE 实时消息 ====================

// 建立推送连接：History补完会收到ready事件，之后才是新消息
function startEventStream() {
    stopEventStream();//关闭旧的SSE
    msgAfter = 0;//游标
    priming = true;//初始阶段，拉取历史记录

    const url = "/api/events?after=0&token=" + encodeURIComponent(getToken());
    const es = new EventSource(url);//创建eventsource对象es
    msgStream = es;//指向eventsource（这条SSE连接）

    // 监听事件，服务端补完历史后发event:ready，从这以后的新消息才累计未读
    es.addEventListener("ready", () => {
        priming = false;
        renderHome();
        updateChatStatus();//顺手刷新一下状态
    });

    // 收到data后默认调用
    es.onmessage = (e) => {
        let m;
        try { m = JSON.parse(e.data); } catch (err) { return; }
        // 断线重连时服务端可能补发已经处理过的消息，按 id 跳过
        if (typeof m.id === "number") {
            if (m.id <= msgAfter) return;
            msgAfter = m.id;//更新游标
        }
        routeMessage(m);//消息分桶
        renderHome();//重新渲染主页
        updateChatStatus();//顺手刷新一下状态
    };

    // 发生错误时触发，EventSource会自动重连（带Last-Event-ID）；这里只处理token失效
    es.onerror = async () => {
        const r = await api("/api/me", { auth: true });
        if (r.status === 401) {
            setToken("");
            showLoggedOut();
            showMsg("登录已失效，请重新登录");
        }
    };
}

// 关闭推送连接
function stopEventStream() {
    if (msgStream !== null) {//msgStream指向一条SSE连接，如果连接不存在就是null
        msgStream.close();
        msgStream = null;
    }
    msgAfter = 0;
    $("msg-list").textContent = "";
}

// 发送消息：当前在哪个会话就发到哪（群聊 or 私聊）
async function doSendMessage() { //async标记这是异步函数，函数内部可以写await
    if (currentKey === null) return; //主页不能发
    const input = $("chat-input");
    const text = input.value.trim();//text存输入的文字
    if (!text) return;

    const body = { text };
    if (currentKey !== GROUP_KEY) body.to = currentKey; //私聊带上收件人

    input.disabled = true;//发送期busy，禁用输入框
    const r = await api("/api/messages", { method: "POST", body, auth: true });
    input.disabled = false;

    if (r.status === 401) {
        setToken("");
        showLoggedOut();
        showMsg("登录已失效，请重新登录");
        return;
    }
    if (!r.ok) {
        showMsg(errText(r));
        return;
    }
    input.value = "";
    input.focus();//光标切回输入框
}

// ==================== 8. 登录态切换 ====================

// 清空所有会话状态（登录/登出时用）
function resetChatState() {
    store.clear();
    onlineUsers = [];
    usersLoaded = false;
    currentKey = null;
    msgAfter = 0;
    priming = true;
    $("msg-list").textContent = "";
    $("conv-list").textContent = "";
    $("online-list").textContent = "";
    $("online-count").textContent = "…";
    $("group-preview").textContent = "还没有消息";
    $("group-time").textContent = "";
    $("group-unread").hidden = true;
    $("chat-title").textContent = "";
    $("chat-status-text").textContent = "";
    $("chat-dot").className = "dot offline";
    $("chat-dot").hidden = false;
    $("chat-view").hidden = true;
    $("home-view").hidden = false;
}

//切换页面：登陆成功，展示主页，隐藏auth-box
function showLoggedIn(name) {
    myName = name; //记住自己是谁，列表里好标“我”
    $("me-name").textContent = name;//有一个me-name的文段要填
    $("who").hidden = false;        //顶部显示：名字 + 退出
    $("auth-box").hidden = true;
    $("app").hidden = false;

    resetChatState();
    renderHome();
    startUsersPolling(); //开始每2秒刷新在线列表
    startEventStream();  //建立 SSE 推送
}

////切换页面：未登录or登出，隐藏主页，展示auth-box
function showLoggedOut() {
    stopUsersPolling(); //停止在线列表轮询
    stopEventStream();  //停止消息推送并清空消息
    myName = ""; //清掉“我”
    resetChatState();
    $("who").hidden = true;
    $("app").hidden = true;
    $("auth-box").hidden = false;
    $("password").value = "";//清空密码框
}

// 登录：成功后把 token 存起来
async function doLogin(name, password) {
    setBusy(true);//禁用所有按钮，等待与服务器通信，发送和接收报文
    const r = await api("/api/login", { method: "POST", body: { username: name, password } });//省略写法 password等价于password：password
    setBusy(false);

    if (!r.ok) {//请求失败
        showMsg(errText(r));//在msg框显示报错文字，默认ok=flase 红字
        return;
    }
    setToken(r.data.token);
    showMsg("");
    showLoggedIn(r.data.username);
}

// 注册：成功后直接接着登录，少让用户再输一次
async function doRegister(name, password) {
    setBusy(true);
    const r = await api("/api/register", { method: "POST", body: { username: name, password } });
    setBusy(false);

    if (!r.ok) {
        showMsg(errText(r));
        return;
    }
    showMsg("注册成功，正在登录…", true);
    await doLogin(name, password);
}

//登出：服务器和浏览器都要删记录
async function doLogout() {
    await api("/api/logout", { method: "POST", auth: true }); //服务端删掉这个token
    setToken("");//传空=登出，浏览器删掉这个token
    showLoggedOut(); //内部会停掉在线列表轮询和 SSE
    showMsg("已退出登录", true);
}

// 页面刷新自动恢复登录态：有 token 就问服务端“我是谁”，token 失效就清掉
async function restore() {
    if (!getToken()) {
        showLoggedOut();
        return;
    }
    const r = await api("/api/me", { auth: true });// auth：true会自动带上token发报文
    if (r.ok && r.data && r.data.username) {//ok正常收到回信，有data且data里有username项
        showLoggedIn(r.data.username);//保持登陆状态，并开始拉在线列表+建立推送
        return;
    }
    setToken("");
    showLoggedOut();
}

// ==================== 9. 事件绑定 ====================

// 绑定表单提交事件
$("auth-form").addEventListener("submit", (e) => {
    e.preventDefault(); // 阻止表单默认刷新页面
    const name = $("username").value.trim();
    const pwd = $("password").value;
    if (!name || !pwd) {
        showMsg("用户名和密码都不能为空");
        return;
    }
    doLogin(name, pwd);
});

$("btn-register").addEventListener("click", () => {
    const name = $("username").value.trim();
    const pwd = $("password").value;
    if (!name || !pwd) {
        showMsg("用户名和密码都不能为空");
        return;
    }
    doRegister(name, pwd);
});

$("btn-logout").addEventListener("click", doLogout);

// 主页：点群聊进群聊区
$("conv-group").addEventListener("click", () => openChat(GROUP_KEY));
$("conv-group").addEventListener("keydown", (e) => { //键盘回车/空格也能进
    if (e.key === "Enter" || e.key === " ") {
        e.preventDefault();
        openChat(GROUP_KEY);
    }
});

// 主页：点在线胶囊开始私聊（点自己只提示）
$("online-list").addEventListener("click", (e) => {
    const chip = e.target.closest(".chip");
    if (!chip) return;
    if (chip.dataset.name === myName) {
        showMsg("不能和自己私聊");
        return;
    }
    openChat(chip.dataset.name);
});

// 主页：点私聊行进入会话
$("conv-list").addEventListener("click", (e) => { //私聊列表用事件委托
    const row = e.target.closest(".item");
    if (row) openChat(row.dataset.key);
});

// 会话页：返回主页
$("btn-back").addEventListener("click", backHome);

// 会话页：回车/点发送
$("chat-form").addEventListener("submit", (e) => {
    e.preventDefault();//阻止表单默认提交行为
    doSendMessage();
});

// ==================== 10. 启动 ====================

restore(); // 页面打开先尝试恢复登录态，前面都是定义一些函数脚本，这里才是开始执行的第一句话，先刷新！