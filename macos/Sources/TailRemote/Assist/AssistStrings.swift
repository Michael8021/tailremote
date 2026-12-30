/// The same words as windows/assist/Assist.cpp.
enum AssistText: Int {
    case tab, title, getCode, copy, connecting, starting, cancel, active, end, offline, failed, uninstall, askUninstall

    private static let words: [String: [String]] = [
        "en": ["Assist", "Let someone help me", "Get code", "Copy", "Connecting…", "Starting…", "Cancel", "Someone is controlling this Mac", "End", "Can't reach the server", "Couldn't start", "Uninstall", "Uninstall TailRemote?"],
        "zh-Hans": ["远程协助", "请人远程帮我", "获取连接码", "复制", "正在连接…", "正在启动…", "取消", "对方正在控制这台电脑", "结束", "连不上服务器", "无法开始协助", "卸载", "卸载 TailRemote？"],
        "zh-Hant": ["遠端協助", "請人遠端幫我", "取得連線碼", "複製", "正在連線…", "正在啟動…", "取消", "對方正在控制這台電腦", "結束", "無法連上伺服器", "無法開始協助", "解除安裝", "解除安裝 TailRemote？"],
        "ja": ["サポート", "遠隔で手伝ってもらう", "コードを取得", "コピー", "接続中…", "起動中…", "キャンセル", "相手がこの Mac を操作中", "終了", "サーバーに接続できません", "開始できませんでした", "アンインストール", "TailRemote をアンインストールしますか？"],
        "ko": ["원격 지원", "원격으로 도움받기", "코드 받기", "복사", "연결 중…", "시작 중…", "취소", "상대방이 이 Mac을 제어 중", "종료", "서버에 연결할 수 없음", "시작할 수 없음", "제거", "TailRemote를 제거할까요?"],
        "de": ["Hilfe", "Hilfe aus der Ferne", "Code abrufen", "Kopieren", "Verbinden…", "Wird gestartet…", "Abbrechen", "Dieser Mac wird gesteuert", "Beenden", "Server nicht erreichbar", "Start fehlgeschlagen", "Deinstallieren", "TailRemote deinstallieren?"],
        "fr": ["Assistance", "Me faire aider à distance", "Obtenir un code", "Copier", "Connexion…", "Démarrage…", "Annuler", "Ce Mac est contrôlé à distance", "Terminer", "Serveur injoignable", "Démarrage impossible", "Désinstaller", "Désinstaller TailRemote ?"],
        "es": ["Asistencia", "Recibir ayuda remota", "Obtener código", "Copiar", "Conectando…", "Iniciando…", "Cancelar", "Están controlando este Mac", "Finalizar", "No se puede conectar al servidor", "No se pudo iniciar", "Desinstalar", "¿Desinstalar TailRemote?"],
        "pt": ["Assistência", "Receber ajuda remota", "Obter código", "Copiar", "Conectando…", "Iniciando…", "Cancelar", "Este Mac está sendo controlado", "Encerrar", "Servidor inacessível", "Não foi possível iniciar", "Desinstalar", "Desinstalar o TailRemote?"]
    ]

    @MainActor
    var string: String { (Self.words[AppLanguage.shared.resolvedCode] ?? Self.words["en"]!)[rawValue] }
}
