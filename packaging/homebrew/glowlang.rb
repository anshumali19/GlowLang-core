# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.16.0"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.0/glowlang-macos-arm64.tar.gz"
      sha256 "3e6eacf80e8a3cf5024b5f648fabd61029682f919a3db40e16f7719a6dd0492c"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.0/glowlang-macos-x64.tar.gz"
      sha256 "0fde6e5192bf2f366fc37175d7918b80db6d99cf4f3656d47d510fd6a174ddbc"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.0/glowlang-linux-x64.tar.gz"
    sha256 "4f563bc8a21400a10a90808313bd3a2dd078a22fb3c4c16c4cd900468bc2466a"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    # glowlang build --c links with these, looked up next to glowlang. Only
    # the Linux archive has them; build --c has not been tried on macOS.
    libexec.install "libglowlang.a", "glowlang_embed.h" if OS.linux?
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
