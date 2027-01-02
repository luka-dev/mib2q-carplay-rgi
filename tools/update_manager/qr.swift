// Apple supplies the encoder on the host. Read the one-time URL on stdin,
// never in a command line, log or request URL.
import CoreImage
import Foundation

guard let input = readLine(), !input.isEmpty, input.utf8.count <= 120,
      let filter = CIFilter(name: "CIQRCodeGenerator") else { exit(1) }
filter.setValue(Data(input.utf8), forKey: "inputMessage")
filter.setValue("M", forKey: "inputCorrectionLevel")
guard let image = filter.outputImage else { exit(1) }
let n = Int(image.extent.width)
var bitmap = [UInt8](repeating: 0, count: n * n)
let context = CIContext(options: [.useSoftwareRenderer: true])
context.render(image, toBitmap: &bitmap, rowBytes: n, bounds: image.extent,
               format: .L8, colorSpace: CGColorSpaceCreateDeviceGray())
var path = ""
for row in 0..<n {
    for column in 0..<n where bitmap[(n - 1 - row) * n + column] < 128 {
        path += "M\(column+4) \(row+4)h1v1h-1z"
    }
}
print("""
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 \(n+8) \(n+8)" shape-rendering="crispEdges">
<rect width="100%" height="100%" fill="white"/><path fill="black" d="\(path)"/></svg>
""")
