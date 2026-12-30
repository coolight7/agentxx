import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'messages.dart';

/// 纯 Dart 实现的 Agentxx Wire 协议客户端
class AgentxxWireClient {
  final Uri uri;
  final String sessionId;
  final String token;
  final String language;

  WebSocket? _ws;
  Timer? _heartbeatTimer;
  final _eventController = StreamController<WireMessage>.broadcast();
  bool _isConnected = false;

  /// 事件广播流
  Stream<WireMessage> get events => _eventController.stream;

  /// 连接状态
  bool get isConnected => _isConnected;

  AgentxxWireClient({
    required String url,
    this.sessionId = '',
    this.token = '',
    this.language = 'en',
  }) : uri = Uri.parse(url);

  /// 建立连接并完成握手
  ///
  /// 服务端 `hello_ack.ok == false` (令牌 / 协议版本 / 会话被拒) 时关掉连接并抛
  /// [StateError], 消息里带服务端给的原因; 超时或连接失败也会把这条连接收掉
  Future<WireHelloAck> connect({Duration timeout = const Duration(seconds: 10)}) async {
    await disconnect();

    final ws = await WebSocket.connect(uri.toString()).timeout(timeout);
    _ws = ws;
    _isConnected = true;

    final ackCompleter = Completer<WireHelloAck>();

    ws.listen(
      (data) {
        try {
          final text = data is String ? data : utf8.decode(data as List<int>);
          final map = jsonDecode(text);
          if (map is Map<String, dynamic>) {
            final msg = parseWireMessage(map);
            if (msg != null) {
              if (msg is WireHelloAck && !ackCompleter.isCompleted) {
                ackCompleter.complete(msg);
              }
              _eventController.add(msg);
            }
          }
        } on Object catch (e, st) {
          _eventController.addError(e, st);
        }
      },
      onDone: () {
        // 旧连接的回调不能动新连接的状态: 只有它还是当前连接才清状态
        if (identical(_ws, ws)) {
          _handleDisconnect();
        }
      },
      onError: (Object err, StackTrace? st) {
        _eventController.addError(err, st);
        if (identical(_ws, ws)) {
          _handleDisconnect();
        }
      },
      cancelOnError: false,
    );

    // 发送 Hello 握手
    final hello = WireHello(
      sessionId: sessionId,
      token: token,
      language: language,
      protocolVersion: 1,
      capabilities: ['host_tools'],
    );
    send(hello);

    final WireHelloAck ack;
    try {
      ack = await ackCompleter.future.timeout(
        timeout,
        onTimeout: () => throw TimeoutException('Waiting for hello_ack timed out'),
      );
    } on Object {
      if (identical(_ws, ws)) {
        await disconnect();
      }
      rethrow;
    }

    if (!ack.ok) {
      // 握手被拒: 关掉连接并抛服务端给的原因, 不进入可用状态
      if (identical(_ws, ws)) {
        await disconnect();
      }
      throw StateError(
        ack.error.isEmpty
            ? 'AgentxxWireClient handshake rejected by server'
            : 'AgentxxWireClient handshake rejected: ${ack.error}',
      );
    }

    _startHeartbeat();
    return ack;
  }

  /// 断开连接
  Future<void> disconnect() async {
    _heartbeatTimer?.cancel();
    _heartbeatTimer = null;
    _isConnected = false;
    final ws = _ws;
    _ws = null;
    if (ws != null) {
      await ws.close();
    }
  }

  void _handleDisconnect() {
    _heartbeatTimer?.cancel();
    _heartbeatTimer = null;
    _isConnected = false;
    _ws = null;
  }

  void _startHeartbeat() {
    _heartbeatTimer?.cancel();
    _heartbeatTimer = Timer.periodic(const Duration(seconds: 15), (_) {
      if (_isConnected && _ws != null) {
        sendRaw({'type': 'ping'});
      }
    });
  }

  /// 发送任意 Wire 消息
  void send(WireMessage msg) {
    sendRaw(msg.toJson());
  }

  /// 发送原始 Map
  void sendRaw(Map<String, dynamic> data) {
    if (_ws != null && _isConnected) {
      _ws!.add(jsonEncode(data));
    } else {
      throw StateError('AgentxxWireClient is not connected');
    }
  }

  /// 发送用户输入
  void sendInput(
    String text, {
    String? model,
    List<WireAttachment> attachments = const [],
    String delivery = '',
    int requestId = 0,
  }) {
    send(WireUserInput(
      sessionId: sessionId,
      text: text,
      model: model ?? '',
      attachments: attachments,
      delivery: delivery,
      requestId: requestId,
    ));
  }

  /// 请求取消当前轮次
  void cancel() {
    send(WireCancel(sessionId: sessionId));
  }

  /// 切换模型
  void selectModel(String model) {
    send(WireSelectModel(sessionId: sessionId, model: model));
  }

  /// 应答一条待处理中断 ([interruptId] 取自 pending_interrupts 条目;
  /// [values] 是表单结果对象; `canceled` 为 true 表示取消这条中断)
  void respondInterrupt(
    int interruptId,
    Object? values, {
    bool canceled = false,
    int requestId = 0,
    String agentId = '',
    String? targetSessionId,
  }) {
    send(WireInterruptResponse(
      agentId: agentId,
      sessionId: targetSessionId ?? sessionId,
      interruptId: interruptId,
      result: values,
      canceled: canceled,
      requestId: requestId,
    ));
  }

  /// 应答嵌入方工具 (Host Tool)
  void respondHostTool(
    int callId, {
    bool isError = false,
    String resultJson = '',
    String errorMessage = '',
  }) {
    send(WireHostToolResult(
      callId: callId,
      ok: !isError,
      resultJson: resultJson,
      errorMessage: errorMessage,
    ));
  }

  /// 注册嵌入方工具
  void registerHostTools(List<WireHostToolInfo> tools) {
    send(WireHostToolRegister(sessionId: sessionId, tools: tools));
  }

  /// 注销嵌入方工具
  void unregisterHostTools(List<String> names) {
    send(WireHostToolUnregister(sessionId: sessionId, names: names));
  }

  /// 关闭并释放资源
  Future<void> dispose() async {
    await disconnect();
    await _eventController.close();
  }
}
