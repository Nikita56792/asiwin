import Foundation

// MARK: - Dynamic Specialize.xml (SpBcd) XML Patcher

public enum SpecializeXmlEncoding: String, Codable, Equatable, Sendable {
    case utf8 = "UTF-8"
    case utf8WithBOM = "UTF-8-BOM"
    case utf16LEWithBOM = "UTF-16LE-BOM"
    case utf16BEWithBOM = "UTF-16BE-BOM"
}

public struct SpecializePatchResult: Equatable, Sendable {
    public let patchedData: Data
    public let patchedXMLString: String
    public let encoding: SpecializeXmlEncoding
    public let removedNodeCount: Int
    public let preservedNodeCount: Int
    public let removedDescriptions: [String]
    public let wasModified: Bool

    public init(
        patchedData: Data,
        patchedXMLString: String,
        encoding: SpecializeXmlEncoding,
        removedNodeCount: Int,
        preservedNodeCount: Int,
        removedDescriptions: [String],
        wasModified: Bool
    ) {
        self.patchedData = patchedData
        self.patchedXMLString = patchedXMLString
        self.encoding = encoding
        self.removedNodeCount = removedNodeCount
        self.preservedNodeCount = preservedNodeCount
        self.removedDescriptions = removedDescriptions
        self.wasModified = wasModified
    }
}

public enum SpecializeXmlPatchError: Error, LocalizedError, Equatable {
    case unsupportedEncoding
    case invalidXML(String)
    case serializationFailed

    public var errorDescription: String? {
        switch self {
        case .unsupportedEncoding:
            return "Неподдерживаемая кодировка Specialize.xml (ожидается UTF-8 или UTF-16)."
        case .invalidXML(let reason):
            return "Невалидный XML в Specialize.xml: \(reason)"
        case .serializationFailed:
            return "Не удалось закодировать пропатченный Specialize.xml."
        }
    }
}

/// Pure-Swift dynamic XML patcher that strips ONLY `<imaging>` / `<component>` (or standalone `<sysprepModule>`)
/// nodes invoking `spbcd.dll` from ANY Windows 11 ARM64 build's `Specialize.xml` (24H2 / 25H2 / 26H2, WIM or ESD),
/// preserving every other node and the original UTF-8 / UTF-16 encoding & BOM.
public enum SpecializeXmlPatcher {

    private static let spbcdNeedle = "spbcd.dll"

    public static func detectEncodingAndDecode(_ data: Data) throws -> (encoding: SpecializeXmlEncoding, text: String) {
        if data.count >= 2 && data[0] == 0xFF && data[1] == 0xFE {
            let payload = data.dropFirst(2)
            guard let text = String(data: payload, encoding: .utf16LittleEndian) else {
                throw SpecializeXmlPatchError.unsupportedEncoding
            }
            return (.utf16LEWithBOM, text)
        }
        if data.count >= 2 && data[0] == 0xFE && data[1] == 0xFF {
            let payload = data.dropFirst(2)
            guard let text = String(data: payload, encoding: .utf16BigEndian) else {
                throw SpecializeXmlPatchError.unsupportedEncoding
            }
            return (.utf16BEWithBOM, text)
        }
        if data.count >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF {
            let payload = data.dropFirst(3)
            guard let text = String(data: payload, encoding: .utf8) else {
                throw SpecializeXmlPatchError.unsupportedEncoding
            }
            return (.utf8WithBOM, text)
        }
        guard let text = String(data: data, encoding: .utf8) else {
            throw SpecializeXmlPatchError.unsupportedEncoding
        }
        return (.utf8, text)
    }

    public static func encode(_ xmlString: String, as encoding: SpecializeXmlEncoding) throws -> Data {
        switch encoding {
        case .utf8:
            guard let data = xmlString.data(using: .utf8) else {
                throw SpecializeXmlPatchError.serializationFailed
            }
            return data
        case .utf8WithBOM:
            guard let body = xmlString.data(using: .utf8) else {
                throw SpecializeXmlPatchError.serializationFailed
            }
            var out = Data([0xEF, 0xBB, 0xBF])
            out.append(body)
            return out
        case .utf16LEWithBOM:
            guard let body = xmlString.data(using: .utf16LittleEndian) else {
                throw SpecializeXmlPatchError.serializationFailed
            }
            var out = Data([0xFF, 0xFE])
            out.append(body)
            return out
        case .utf16BEWithBOM:
            guard let body = xmlString.data(using: .utf16BigEndian) else {
                throw SpecializeXmlPatchError.serializationFailed
            }
            var out = Data([0xFE, 0xFF])
            out.append(body)
            return out
        }
    }

    public static func patch(xmlString: String, encoding: SpecializeXmlEncoding = .utf8) throws -> SpecializePatchResult {
        // libxml2 receives Swift String as UTF-8; normalize declaration encoding for parsing so
        // UTF-16-declared strings parse cleanly, then restore the exact original encoding on output.
        let parseableXml = xmlString.replacingOccurrences(
            of: #"(<\?xml[^?]*encoding\s*=\s*["'])[^"']+(["'])"#,
            with: "$1utf-8$2",
            options: [.regularExpression, .caseInsensitive]
        )
        let doc: XMLDocument
        do {
            doc = try XMLDocument(xmlString: parseableXml, options: [.nodePreserveAll])
        } catch {
            throw SpecializeXmlPatchError.invalidXML(error.localizedDescription)
        }

        guard let root = doc.rootElement() else {
            throw SpecializeXmlPatchError.invalidXML("Отсутствует корневой XML-элемент.")
        }

        var removedDescriptions: [String] = []
        var removedCount = 0

        // Walk recursively, inspecting `<imaging>` and `<component>` containers first,
        // and standalone `<sysprepModule>` elements if not inside an `<imaging>`/`<component>` node.
        func pruneElement(_ element: XMLElement) {
            let children = (element.children ?? []).compactMap { $0 as? XMLElement }
            for child in children {
                let tag = (child.localName ?? child.name ?? "").lowercased()
                if tag == "imaging" || tag == "component" {
                    if subtreeReferencesSpBcd(child) {
                        let moduleDescendants = collectModuleElements(in: child)
                        let nonSpBcdModules = moduleDescendants.filter { !elementDirectlyReferencesSpBcd($0) }
                        if nonSpBcdModules.isEmpty {
                            // Dedicated SpBcd <imaging> / <component> block -> remove the whole node cleanly
                            let desc = describeRemovedNode(child)
                            child.detach()
                            removedCount += 1
                            removedDescriptions.append(desc)
                        } else {
                            // Mixed container: strip ONLY the specific child element(s) invoking spbcd.dll
                            for mod in moduleDescendants where elementDirectlyReferencesSpBcd(mod) {
                                let desc = describeRemovedNode(mod)
                                mod.detach()
                                removedCount += 1
                                removedDescriptions.append(desc)
                            }
                        }
                    } else {
                        // Recurse in case of nested <component> inside <settings>/<imaging>
                        pruneElement(child)
                    }
                } else if isModuleElement(tag) && elementDirectlyReferencesSpBcd(child) {
                    let desc = describeRemovedNode(child)
                    child.detach()
                    removedCount += 1
                    removedDescriptions.append(desc)
                } else {
                    pruneElement(child)
                }
            }
        }

        pruneElement(root)

        let preservedCount = countImagingAndComponentNodes(in: root)
        let serialized: String
        if removedCount == 0 {
            serialized = xmlString
        } else {
            switch encoding {
            case .utf8, .utf8WithBOM:
                doc.characterEncoding = "utf-8"
            case .utf16LEWithBOM, .utf16BEWithBOM:
                doc.characterEncoding = "utf-16"
            }
            let rendered = doc.xmlString(options: [.nodePrettyPrint, .nodePreserveAttributeOrder])
            serialized = rendered + "\n"
        }

        let encodedData = try encode(serialized, as: encoding)
        // Strictly verify final encoded bytes parse cleanly as valid XML in their real target encoding!
        do {
            _ = try XMLDocument(data: encodedData, options: [])
        } catch {
            throw SpecializeXmlPatchError.invalidXML("Пост-валидация XML не пройдена: \(error.localizedDescription)")
        }

        return SpecializePatchResult(
            patchedData: encodedData,
            patchedXMLString: serialized,
            encoding: encoding,
            removedNodeCount: removedCount,
            preservedNodeCount: preservedCount,
            removedDescriptions: removedDescriptions,
            wasModified: removedCount > 0
        )
    }

    public static func patch(data: Data) throws -> SpecializePatchResult {
        let (encoding, text) = try detectEncodingAndDecode(data)
        return try patch(xmlString: text, encoding: encoding)
    }

    public static func patchFile(at url: URL, backupOriginal: Bool = true) throws -> SpecializePatchResult {
        let originalData = try Data(contentsOf: url)
        let result = try patch(data: originalData)
        if result.wasModified {
            if backupOriginal {
                let backupURL = url.appendingPathExtension("asiwin-orig")
                if !FileManager.default.fileExists(atPath: backupURL.path) {
                    try originalData.write(to: backupURL, options: .atomic)
                }
            }
            try result.patchedData.write(to: url, options: .atomic)
        }
        return result
    }

    public static let standalonePatcherScriptFileName = "asiwin_patch_specialize.ps1"

    /// Renders a standalone PowerShell script (`asiwin_patch_specialize.ps1`) for WinPE / rescue invocation
    /// that dynamically removes all `spbcd.dll` nodes from any Windows 11 build's `Specialize.xml`.
    public static func renderStandaloneWinPEPatcherScript() -> String {
        """
        #Requires -Version 5.1
        param(
            [Parameter(Mandatory = $true)]
            [string]$Path
        )
        $ErrorActionPreference = "Stop"

        \(renderWinPEPowerShellPatcher())

        $removed = Invoke-AsiWinPatchSpecializeXml -Path $Path
        Write-Host "[AsiWin-SpBcd] Completed (removed=$removed) for $Path"
        exit 0
        """
    }

    // MARK: - Embedded WinPE PowerShell Dynamic XML Patcher (Works on Any Win11 24H2/25H2/26H2 Build)

    public static func renderWinPEPowerShellPatcher() -> String {
        #"""
        function Invoke-AsiWinPatchSpecializeXml {
            param(
                [Parameter(Mandatory = $true)]
                [string]$Path
            )
            if (-not (Test-Path -LiteralPath $Path)) {
                Write-Host "[AsiWin-SpBcd] Specialize.xml not found at $Path (skipping)."
                return 0
            }

            $rawBytes = [System.IO.File]::ReadAllBytes($Path)
            $encoding = [System.Text.UTF8Encoding]::new($false)
            if ($rawBytes.Length -ge 2 -and $rawBytes[0] -eq 0xFF -and $rawBytes[1] -eq 0xFE) {
                $encoding = [System.Text.UnicodeEncoding]::new($false, $true)
            } elseif ($rawBytes.Length -ge 2 -and $rawBytes[0] -eq 0xFE -and $rawBytes[1] -eq 0xFF) {
                $encoding = [System.Text.UnicodeEncoding]::new($true, $true)
            } elseif ($rawBytes.Length -ge 3 -and $rawBytes[0] -eq 0xEF -and $rawBytes[1] -eq 0xBB -and $rawBytes[2] -eq 0xBF) {
                $encoding = [System.Text.UTF8Encoding]::new($true)
            }

            $xmlText = $encoding.GetString($rawBytes).TrimStart([char]0xFEFF)
            $xmlDoc = New-Object System.Xml.XmlDocument
            $xmlDoc.PreserveWhitespace = $true
            $xmlDoc.LoadXml($xmlText)

            $removed = 0
            $targets = New-Object System.Collections.Generic.List[System.Xml.XmlNode]
            foreach ($node in $xmlDoc.SelectNodes("//*[local-name()='imaging' or local-name()='component']")) {
                if ($node.OuterXml.ToLowerInvariant().Contains("spbcd.dll")) {
                    $mods = $node.SelectNodes(".//*[local-name()='sysprepModule' or local-name()='sysprepProvider' or local-name()='module']")
                    $nonSpBcd = @($mods | Where-Object { -not $_.OuterXml.ToLowerInvariant().Contains("spbcd.dll") })
                    if ($nonSpBcd.Count -eq 0) {
                        $targets.Add($node)
                    } else {
                        foreach ($m in $mods) {
                            if ($m.OuterXml.ToLowerInvariant().Contains("spbcd.dll")) {
                                $targets.Add($m)
                            }
                        }
                    }
                }
            }
            foreach ($mod in $xmlDoc.SelectNodes("//*[local-name()='sysprepModule']")) {
                if ($mod.OuterXml.ToLowerInvariant().Contains("spbcd.dll") -and -not $targets.Contains($mod)) {
                    $ancestorMarked = $false
                    $cur = $mod.ParentNode
                    while ($null -ne $cur) {
                        if ($targets.Contains($cur)) { $ancestorMarked = $true; break }
                        $cur = $cur.ParentNode
                    }
                    if (-not $ancestorMarked) { $targets.Add($mod) }
                }
            }

            foreach ($t in $targets) {
                if ($null -ne $t.ParentNode) {
                    [void]$t.ParentNode.RemoveChild($t)
                    $removed++
                }
            }

            if ($removed -gt 0) {
                $backupPath = "$Path.asiwin-orig"
                if (-not (Test-Path -LiteralPath $backupPath)) {
                    [System.IO.File]::WriteAllBytes($backupPath, $rawBytes)
                }
                $settings = New-Object System.Xml.XmlWriterSettings
                $settings.Encoding = $encoding
                $settings.Indent = $true
                $writer = [System.Xml.XmlWriter]::Create($Path, $settings)
                try {
                    $xmlDoc.Save($writer)
                } finally {
                    $writer.Dispose()
                }
                Write-Host "[AsiWin-SpBcd] Dynamically removed $removed spbcd.dll node(s) from $Path (encoding=$($encoding.WebName))."
            } else {
                Write-Host "[AsiWin-SpBcd] No spbcd.dll nodes found in $Path (already clean)."
            }
            return $removed
        }
        """#
    }

    // MARK: - Private XML Helpers

    private static func isModuleElement(_ lowerTag: String) -> Bool {
        lowerTag == "sysprepmodule" || lowerTag == "sysprepprovider" || lowerTag == "module"
    }

    private static func elementDirectlyReferencesSpBcd(_ element: XMLElement) -> Bool {
        for attr in element.attributes ?? [] {
            if let val = attr.stringValue?.lowercased(), val.contains(spbcdNeedle) {
                return true
            }
        }
        // Only check direct text children (not descendant elements)
        for child in element.children ?? [] where child.kind == .text {
            if let val = child.stringValue?.lowercased(), val.contains(spbcdNeedle) {
                return true
            }
        }
        return false
    }

    private static func subtreeReferencesSpBcd(_ element: XMLElement) -> Bool {
        if elementDirectlyReferencesSpBcd(element) {
            return true
        }
        for child in (element.children ?? []).compactMap({ $0 as? XMLElement }) {
            if subtreeReferencesSpBcd(child) {
                return true
            }
        }
        return false
    }

    private static func collectModuleElements(in element: XMLElement) -> [XMLElement] {
        var found: [XMLElement] = []
        for child in (element.children ?? []).compactMap({ $0 as? XMLElement }) {
            let tag = (child.localName ?? child.name ?? "").lowercased()
            if isModuleElement(tag) {
                found.append(child)
            } else {
                found.append(contentsOf: collectModuleElements(in: child))
            }
        }
        return found
    }

    private static func countImagingAndComponentNodes(in element: XMLElement) -> Int {
        var count = 0
        for child in (element.children ?? []).compactMap({ $0 as? XMLElement }) {
            let tag = (child.localName ?? child.name ?? "").lowercased()
            if tag == "imaging" || tag == "component" {
                count += 1
            }
            count += countImagingAndComponentNodes(in: child)
        }
        return count
    }

    private static func describeRemovedNode(_ element: XMLElement) -> String {
        let tag = element.localName ?? element.name ?? "node"
        if let nameAttr = element.attribute(forName: "name")?.stringValue {
            return "<\(tag) name=\"\(nameAttr)\">"
        }
        if let modAttr = element.attribute(forName: "moduleName")?.stringValue {
            return "<\(tag) moduleName=\"\(modAttr)\">"
        }
        if let identity = (element.children ?? [])
            .compactMap({ $0 as? XMLElement })
            .first(where: { ($0.localName ?? $0.name ?? "").lowercased() == "assemblyidentity" }),
           let idName = identity.attribute(forName: "name")?.stringValue {
            return "<\(tag) assembly=\"\(idName)\">"
        }
        return "<\(tag)>"
    }
}
