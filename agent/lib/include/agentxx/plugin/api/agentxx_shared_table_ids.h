/// agentxx 共享表的 IID (主程序实现, 结构体在插件框架)
///
/// 这些表由主程序提供实现: 网络与形态表两端都有, 声明式界面表只在 client 端;
/// 表结构体、版本与基线在 `pluginxx/api/{net,kinds,ui}.h`。
#ifndef AGENTXX_PLUGIN_API_AGENTXX_SHARED_TABLE_IDS_H
#define AGENTXX_PLUGIN_API_AGENTXX_SHARED_TABLE_IDS_H

/// 网络 (HTTP / TCP / WS / UDP; 插件不直接建连接)
#define AGENTXX_INTERFACE_NET "agentxx.net"
/// 插件形态表 (插件清单里的 kind 由形态运行器登记)
#define AGENTXX_INTERFACE_KIND "agentxx.kind"
/// 声明式界面表 (声明项 / 内容 / 插件自建插槽 / 通知; 结构体是 `PluginxxUiInterface`)
#define AGENTXX_INTERFACE_UI "agentxx.client.ui_content"

#endif /* AGENTXX_PLUGIN_API_AGENTXX_SHARED_TABLE_IDS_H */
