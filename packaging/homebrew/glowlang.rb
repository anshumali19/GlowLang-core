# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.17.5"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.5/glowlang-macos-arm64.tar.gz"
      sha256 "ac1fec9fa6067fe43452fbe46a6fe426d273b1c293e6c64543b354c4226673b9"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.5/glowlang-macos-x64.tar.gz"
      sha256 "82a50e4670412393e9e40ac6e29928140890a0a645d022a21532fd93014f9aa8"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.5/glowlang-linux-x64.tar.gz"
    sha256 "c8c69163ea05e1610bc8b4ec7176b00f7c92a22dda68e077c8cb4167ad57db0a"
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
