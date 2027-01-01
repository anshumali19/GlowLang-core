# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.17.6"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.6/glowlang-macos-arm64.tar.gz"
      sha256 "2d4e49a4333fac79492f17460999626cd533a0677b7ff5fa76a876eb9a89d9c7"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.6/glowlang-macos-x64.tar.gz"
      sha256 "f69b1c2626a387892fe8c37590f087a009c8fc01585d66a9deb043e2e9432820"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.6/glowlang-linux-x64.tar.gz"
    sha256 "ae039537005c45c539c9b18635c0701c87ab856d573a6e69a2f989737e471968"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    # glowlang build --c links with these, looked up next to glowlang.
    libexec.install "libglowlang.a", "glowlang_embed.h"
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
