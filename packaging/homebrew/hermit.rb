# Homebrew formula for hermit.
#
# This is the source of truth; publish it by copying it to the tap repo
# github.com/xV4L3x/homebrew-tap as Formula/hermit.rb. Users then:
#
#     brew install xV4L3x/tap/hermit
#   or: brew tap xV4L3x/tap && brew install hermit
#
# It builds from one GitHub source tarball. The install is fully offline (as
# Homebrew's sandbox requires): the native engine (_libhbc) is compiled with
# cmake against Homebrew's pybind11 - CMakeLists prefers find_package over the
# FetchContent fallback, so no network is hit at configure time - and dropped
# into a virtualenv next to the pure-Python REPL (the `cli` package), which the
# `hermit` launcher runs.
#
# Finalising a release (run on a machine with Homebrew, after pushing the tag):
#   1. Point `url` at the new tag and update its sha256:
#        curl -sL https://github.com/xV4L3x/hermit/archive/refs/tags/vX.Y.Z.tar.gz | shasum -a 256
#   2. Generate the Python `resource` blocks for the REPL's runtime deps
#      (rich, prompt_toolkit, click, Pygments and their transitive deps). The
#      deps live in packaging/pypi/hermit/pyproject.toml, which is not the root
#      project, so point the resource tool at it, e.g. with a scratch venv:
#        python3 -m venv /tmp/rv && /tmp/rv/bin/pip install \
#          rich prompt_toolkit click Pygments
#        pipx run homebrew-pypi-poet -f rich prompt_toolkit click Pygments  # emits resource stanzas
#      then paste the stanzas where marked below.
#   3. Audit and test:
#        brew audit --strict --new Formula/hermit.rb
#        brew install --build-from-source Formula/hermit.rb
#        brew test hermit
class Hermit < Formula
  include Language::Python::Virtualenv

  desc "Reverse-engineer and patch Hermes bytecode from React Native apps"
  homepage "https://github.com/xV4L3x/hermit"
  url "https://github.com/xV4L3x/hermit/archive/refs/tags/v0.4.0.tar.gz"
  sha256 "1be9375ba54da3c46dcd45677466ad2e6ce9d8c85de410f67210f5802c86a17a"
  license "MIT"
  head "https://github.com/xV4L3x/hermit.git", branch: "main"

  depends_on "cmake" => :build
  depends_on "pybind11" => :build
  depends_on "python@3.13"

  # >>> BEGIN generated resources (regenerate with the step-2 recipe above) >>>
  resource "click" do
    url "https://files.pythonhosted.org/packages/45/37/edbf1b0707709013c0cf2e8317e03d97ed29bf4cac709fe328904ae92a38/click-8.5.1.tar.gz"
    sha256 "9bbfada76703fd1d784b83eea012e3e8c6a001a876543ef104fa56aaaeb072b4"
  end

  resource "markdown-it-py" do
    url "https://files.pythonhosted.org/packages/d6/42/7307c420a8571c10f5a10ecc9f5cccbb433093f4ba69e03f32efb09e05e6/markdown_it_py-4.4.0.tar.gz"
    sha256 "fd3818d620986c906b06e15cd8d2013a55fe58c948ce1fe6f2ebf926145a0503"
  end

  resource "mdurl" do
    url "https://files.pythonhosted.org/packages/d6/54/cfe61301667036ec958cb99bd3efefba235e65cdeb9c84d24a8293ba1d90/mdurl-0.1.2.tar.gz"
    sha256 "bb413d29f5eea38f31dd4754dd7377d4465116fb207585f97bf925588687c1ba"
  end

  resource "prompt-toolkit" do
    url "https://files.pythonhosted.org/packages/7d/ea/39b988c938f75cb75d7045b5c69f8bfed47ee2152c8837fb403de29d6fb8/prompt_toolkit-3.0.53.tar.gz"
    sha256 "9ec8a0ad96d5c56148b3f914aa79c1564c3fde5d2e6b876e7bc327e353cf8fa6"
  end

  resource "Pygments" do
    url "https://files.pythonhosted.org/packages/79/ed/5d12f19e8ad5e6a2ba0e1e10cdb1de6ee77a266065dc893645412aeb82bc/pygments-2.21.1.tar.gz"
    sha256 "53c6f74de0141a082ac434e208b3f467b4698804b75b40e5e1570f331b04243d"
  end

  resource "rich" do
    url "https://files.pythonhosted.org/packages/c0/8f/0722ca900cc807c13a6a0c696dacf35430f72e0ec571c4275d2371fca3e9/rich-15.0.0.tar.gz"
    sha256 "edd07a4824c6b40189fb7ac9bc4c52536e9780fbbfbddf6f1e2502c31b068c36"
  end

  resource "wcwidth" do
    url "https://files.pythonhosted.org/packages/26/a7/47de4acf6d05145685a9c8ac9de666af935a1cf491197e8add76d4c4f21d/wcwidth-0.9.6.tar.gz"
    sha256 "17ed780897b9dcc95eb71324425b2bc0500a6f4d4f2461db6ac4fd212daa3f3c"
  end
  # <<< END generated resources <<<

  def install
    venv = virtualenv_create(libexec, "python3.13")

    # 1. Pure-Python runtime dependencies (the generated resource blocks).
    venv.pip_install resources

    # 2. Compile the native extension against the venv's interpreter and
    #    Homebrew's pybind11, then place it in the venv's site-packages.
    system "cmake", "-S", ".", "-B", "build",
           "-DCMAKE_BUILD_TYPE=Release",
           "-DHERMIT_BUILD_TESTS=OFF",
           "-DPython3_EXECUTABLE=#{libexec}/bin/python"
    system "cmake", "--build", "build", "--target", "_libhbc"

    sitep = libexec/Language::Python.site_packages(libexec/"bin/python")
    sitep.install Dir["build/bindings/_libhbc*.so"]
    sitep.install "bindings/_libhbc.pyi", "bindings/py.typed"

    # 3. The pure-Python REPL package (no build backend needed - just the files),
    #    and a launcher that runs it with the venv interpreter. -P: never import
    #    a `cli` package from the directory hermit is run in.
    sitep.install "cli"
    (libexec/"bin/hermit").write <<~SH
      #!/bin/sh
      exec "#{libexec}/bin/python" -P -m cli.main "$@"
    SH
    chmod 0755, libexec/"bin/hermit"
    bin.install_symlink libexec/"bin/hermit"
  end

  test do
    assert_match "hermit #{version}", shell_output("#{bin}/hermit --version")
  end
end
