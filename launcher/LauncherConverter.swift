// Where Apple's Metal Shader Converter is downloaded from. The address is one line in macky-core's
// config/metal-shader-converter.txt on `main`, read each time the player asks for it: when Apple moves the file,
// changing that line is enough for every launcher already installed (docs/launcher.md).
import AppKit

enum AppleConverter {
    static let list = URL(string: "https://raw.githubusercontent.com/MackyGames/macky-core/main/config/metal-shader-converter.txt")!

    /// Only Apple's own site: a wrong line there can never send a player anywhere else.
    static func address(in text: String) -> URL? {
        let line = text.split(whereSeparator: \.isNewline).first.map { $0.trimmingCharacters(in: .whitespaces) } ?? ""
        guard let url = URL(string: line), url.scheme == "https", url.host() == "developer.apple.com",
              url.user() == nil, url.port == nil else { return nil }
        return url
    }
    static func find(_ list: URL = list) async -> URL? {
        let request = URLRequest(url: list, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 15)
        guard let (data, answer) = try? await URLSession(configuration: .ephemeral).data(for: request),
              (answer as? HTTPURLResponse).map({ $0.statusCode == 200 }) ?? list.isFileURL, data.count < 4096 else { return nil }
        return address(in: String(decoding: data, as: UTF8.self))
    }
}
