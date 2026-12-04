# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.14.0"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.14.0/glowlang-macos-arm64.tar.gz"
      sha256 "16d1bbf773ba783ecda681af6adea405db827e40c7d369aca5dea1f87dcd91ff"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.14.0/glowlang-macos-x64.tar.gz"
      sha256 "15d7db525320ffa957198e8b0da0d62551d51afbc53c8da0ab67d850a27b7c56"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.14.0/glowlang-linux-x64.tar.gz"
    sha256 "65939fb03fcb8bddb8222677fb0a42abda4a5bfcbac7b29c645b37ba42ef5503"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
